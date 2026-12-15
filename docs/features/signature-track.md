# Signature track

The signature track and its time signature events, with pickup bars (#156, reference manual pp. 163, 1468-1470). The
signature map itself, which converts between ticks and bars and beats, is the time model's (#13,
`engine/time/signaturemap.h`); the tempo next to it is the tempo track's ([tempo-track.md](tempo-track.md)).

## Engine

- **Time signature events** are the project's signature changes (`time::SignatureChange`): a bar, zero-based, and a
  signature of 1 to 99 beats of a whole, half, quarter, eighth or sixteenth note. The first is at the first bar and
  stays; the transport bar's signature (`project.set` `signature`) is its signature. `signature.add` adds one at a bar
  (or `"cursor"`: the bar the project cursor is in, Insert Time Signature Event) or changes the one there; two equal
  signatures in a row are two events. `signature.set` changes events named by their bars, all at once (`to`,
  `numerator`, `denominator`); `signature.remove` removes them. Each is an undo step that emits `signature.changed`
  with the project's signatures, as `project.get` has them; undo and redo emit `project.changed`. A bar whose start
  is past the longest possible project (`longestProjectTicks`, about 2.9 billion bars of 4/4 at 120 BPM and 48 kHz)
  is refused, before the bars' ticks could overflow; so is a tempo track file's or a project file's, counted at the
  lowest sample rate, as a tempo track file has none.
- **Lock** (p. 163): `track.set` `lock` on the signature track. While it is on, `signature.add`, `signature.set`,
  `signature.remove` and Process Bars (`tempo.processBars`) are refused, and so are `tempo.import` and
  `midiFile.import` with `tempo` when they would change the time signature events; a file whose events are the
  project's still imports, and a MIDI file with `tempo` false too. The transport bar's signature (`project.set`) still
  sets the first event. GNUbase's entry keeps it with the track.
- **Bars move, positions stay.** Events, parts, markers and automation keep their positions in ticks or samples, so
  a signature change moves the bars under them. The bars and beats ruler, the grid, snapping, bar-wise lengths and
  bar positions everywhere follow the signature map.
- **Pickup bars**: a short first bar, such as 1/4 at bar 1 and 4/4 from bar 2. Project Setup's bar offset of -1
  numbers it bar 0, so that the first full bar is bar 1.
- **The signature track** is a track type (`signature`): a project has one at most, without a channel, at the top
  level. It only shows the signatures, which are the project's: removing it keeps them, and its lock goes with it.
  GNUbase's entry keeps the track; `project.xml` has the signatures as its time signature points, as before.

**Click patterns** belong to individual signature events (#101, reference manual pp. 163, 322, 1470). `signature.add`
and `signature.set` accept `clickPattern`, an array of up to 64 accents, 1-4 or 0 for mute. An empty array resets the
event to the project-wide pattern; omitting it keeps its current pattern. Nonempty patterns are included with events in
`project.get`, command results and `signature.changed`, and saved in the native project entry. Editing a pattern is one
undo step per command and obeys Lock. Moves, removal, undo and Process Bars preserve the ownership; see
[metronome.md](metronome.md).

## UI

- **The signature track's lane** (`ui::SignatureLane`, `src/ui/signaturetrack.h`): a `ui::SignatureRow` over the
  signature track's lane in the event display, following the project and the view, with a `.signature-event` per
  event at the start of its bar, its signature as text, over the bars in the lane's background (p. 163): a
  `.signature-bar` at each bar start in view, whatever the ruler's time format, or at every second, fourth and so on
  where they would be less than 8 dp apart. With the display's object selection tool a click on an event
  selects it (Ctrl adds or removes it) and a drag moves the selected ones to the nearest bar (`signature.set`); the
  draw tool adds an event at the nearest bar with the signature there (`signature.add`) and opens it for editing, the
  erase tool removes events but the first. A double click opens an event: a `.signature-field` over it, where Enter
  sets the signature typed, such as "7/8"; a press elsewhere in the row closes it, and a press on empty space with the
  select tool deselects the events. The project window selects events, markers, a range or time signature events, one
  of them at a time: selecting one deselects the others or ends the range, so Backspace and Delete (`edit.delete`)
  remove what was selected last. A lane that isn't shown, such as without the signature track, has none selected. A
  drag or a signature the engine refuses, such as a move onto a bar that has an event, shows why in the event
  display's `#edit-refused` (`EventDisplay::showRefusal`).
- **Insert Time Signature Event** (p. 1469): the UI command `signature.insertAtCursor`, without a key until the user
  gives it one, opens `resources/ui/insert-signature.rml` with the signature at the project cursor; OK adds a time
  signature event with the numerator and denominator typed at the bar the cursor is in (`signature.add` with `bar:
  "cursor"`), or changes the one there. What isn't a whole number, or a signature the engine refuses, shows
  `#insert-signature-message` and keeps the dialog open.
- **Global tracks in the MIDI editors** (p. 1144): the signature and tempo tracks are global tracks that the editor
  window can show ([midi-editors.md](midi-editors.md)).
- **The tempo track editor's time signature display** (pp. 1468-1469): the same row under the editor's ruler, with
  the editor's tools. The info line shows the first selected time signature event instead of a tempo event: its bar
  as the ruler numbers it and its signature, which a signature typed changes for the selected events. Backspace and
  Delete remove the selected events.
- Lengths in bars and beats, such as the info line's, count the bars from their start: two bars from the third beat
  of a 4/4 bar before a 3/4 bar end on the third beat of the bar after it.
- Project > Add Track has a Signature page. The track list leaves the signature track out of Duplicate Tracks, Move
  Selected Tracks to New Folder and drags into folders, and shows its Lock (`signatureLock`, `.checked` while on) and
  Signature Track Options (pp. 163-164, `signatureOptions`), a list whose Process Bars Dialog opens Process Bars
  ([time-warp.md](time-warp.md)), both in the user setting `ui.trackControls`. Remove Empty Tracks, the engine
  command `track.removeEmpty`, never removes it.
- **Click pattern options** (p. 163), in Signature Track Options and `ui::SignatureLane::clickPatternOption`, on the
  time signature events selected on the project window's lane. Copy Click Pattern to Clipboard copies the first
  selected event's pattern, its own or else the one it clicks (the project's for its signature, else the default
  one), with its signature. Paste Click Pattern to Selected Signatures gives it to the selected events; they must all
  have that signature, as the manual's "equal" signatures, or the event display says why and nothing changes. Apply
  Click Pattern to Equal Signatures gives it to every event of that signature, selected or not. Reset Click Pattern to
  Default takes the selected events' own patterns, or without a selection every event's, so that they click the
  project's pattern for their signature again. Each is one `signature.set` with `clickPattern`, one undo step, which
  Lock refuses; the clipboard is the UI's, as only these options use it. Copy without a selected event and Paste or
  Apply with nothing copied change nothing, and the event display says why. An option runs when it is chosen, with a
  click on it or the click or Enter that closes the list on it, not while the arrow keys move over it. When the list
  loses focus without a choice, it shows its name again.
- **Show Click Patterns** (p. 163), the option after them, which reads Hide Click Patterns while they are shown, turns
  the signature track's `showClickPatterns` on or off (`track.set`, saved with the project). While it is on, each time
  signature event on the lane shows the pattern it clicks under its signature, as wide as its bar: its own, else the
  project's for its signature, else the default one, a `.click` per click whose height is its accent (`accent-1` to
  `accent-4`, `accent-0` for a muted click). A double click on the plus sign next to the signature opens the Click
  Pattern Editor on that event (p. 322, `ui::ClickPatternEditor`, [metronome.md](metronome.md)): its edits give the
  event a pattern of its own, one `signature.set` and undo step each, which Lock refuses. The editor follows undo and
  other clients, and closes when its event goes or gets another signature.
- **The Signature Track Inspector** (p. 183): with the signature track selected, the inspector's Signature Track
  section lists every time signature event with its bar, its signature and the click pattern it clicks, its own or
  else the project's for its signature, else the default one. A double click on the bar changes the event's position
  (`signature.set` `to`, taking bar numbers from 1; the first event always stays at bar 1, so its field is disabled)
  and a double click on the signature changes its time signature (`signature.set` `numerator` and `denominator`),
  one undo step each and keeping the event's click pattern. A double click on a pattern opens the Click Pattern
  Editor on that event (p. 321, `ui::ClickPatternEditor`, [metronome.md](metronome.md)): its edits give the event a
  pattern of its own, one `signature.set` and undo step each, which Lock refuses. Text that isn't a bar or a
  signature, a bar another event has and edits while the track is locked change nothing and show the event's values
  again. The list follows the project, undo, other clients and `metronome.changed`, and the editor closes when its
  event goes or gets another signature.
- **The info line** (p. 321): while time signature events are selected on the project window's lane, it shows the first
  one in timeline order with its signature (Sign.), its bar (Bar) and the click pattern it clicks (Pattern); a click
  on the pattern opens the Click Pattern Editor on that event ([inspector.md](inspector.md)). The editor closes when
  another event shows or none does.

## Not yet

Rendering the click between the locators (p. 164); signature events in the middle of a bar.

## Tests

`tests/signature_tests.cpp`: the signature track's limits, adding, changing, moving and removing events, the first
event, events at the cursor, bars past the longest project, a pickup bar with events keeping their positions, undo,
saving and loading, and Lock, also for Process Bars and the tempo track and MIDI file imports, and Show Click Patterns
saved with the project.
`tests/tempo_tests.cpp`: tempo track files with bars past the longest project.
`tests/signaturetrack_ui_tests.cpp`: typed signatures, the bars and beats ruler across signature changes, the row on
the signature track's lane with clicks that add, edit, move and erase events, and the tempo track editor's time
signature display with its info line, draw tool and Delete, the project window's lane with Delete, Backspace, a press
on empty space and a refused drag, the tempo track editor's refused drag, the time signature events, markers and
range selected one at a time and a hidden lane without a selection, the bars in the lane's background, and Insert
Time Signature Event, and the click pattern options: copying an event's own, the project's or the default pattern,
pasting it into equal signatures only, applying it, resetting the selected events or all, each in one undo step, from
the track list with the refusals in the event display, and Show Click Patterns with each event's own, the project's or
the default pattern, as wide as its bar, the editor that its plus sign opens editing the event's own pattern in one
undo step and closing when the event goes, the Signature Track Inspector's list of the events with the pattern each
clicks and its editor on the event's own pattern, its editing of each event's bar and signature in one undo step
with the first event's bar disabled and invalid or refused values shown again, and the info line's Sign., Bar and
Pattern fields for the first selected event with the editor the pattern opens. `tests/timeformat_tests.cpp`: lengths
in bars across signature changes.
`tests/tracklist_tests.cpp`: the track list's commands leaving the signature track out, its Lock and its options.
