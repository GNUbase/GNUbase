# Chord pads

The chord pads and the chord assistant (#174, #1089, reference manual pp. 1346-1391): pads with chords that play and
record from the mouse or a MIDI keyboard, the root key, players and their voicings, the plain chords, pattern and
sections player modes, presets, step input and the List, Proximity and Circle of Fifths assistants. They build on the
chord track's music theory ([chord-track.md](chord-track.md)).

## Engine

- **The pads** (`Project::chordPads`, `engine/document/chordpads.h`) are saved with the project, in GNUbase's entry
  of the project file. A new project has twelve pads with the major preset on C (C, Dm, Em, F, G, Am, Bdim, five
  unassigned). Each pad has a chord (`midi::chordName`, empty while unassigned), a voicing (the inversion of its basic
  voicing, -12 to 12), adaptive voicing and a lock. `chordPads.get` describes them with each pad's degree in the root
  key, in the scale of the loaded preset (`preset`: in D dorian F is `III`), as a roman numeral (`V`, `ii`, `vii°`,
  `bVII`), its pitches and its remote key; `chordPads.changed` announces every change, also undo and redo. Every
  command that changes them is an undo step. A project file without pads keeps the twelve default ones, and an adaptive
  voicing reference that is no pad becomes none.
- **Players** (pp. 1376-1377): the pads have players (`players`, at least one) and play the selected one's voicings
  (`player`). A basic player has an Octave Offset (`octaveOffset`), a piano or guitar player a Chord Voicing Style of
  the chord track's voicing libraries (`midi::voiceChord` with a `midi::VoicingStyle`,
  [chord-track.md](chord-track.md)). `chordPads.addPlayer`, `chordPads.setPlayer` (name, style, octave offset) and
  `chordPads.removePlayer` (not the last) are the Player Settings pane's Add, Rename and Delete; `chordPads.set`
  `player` selects one. A project file from before the players has one basic player with its octave offset.
- **Players on several tracks** (p. 1377): a player can have a MIDI or instrument track (`track`, one player a track).
  The selected player and those with a track play: a player's track gets its voicings, every other track the selected
  player's. Removing the track takes it from its player in the same undo step; in a project file, a player's track that
  is no MIDI or instrument track of the project, or another player's, becomes none. Each pad has a voicing per player
  (`voicings`; `voicing` is the selected player's), and changing a pad's voicing changes the selected player's only (p.
  1378). The render snapshot carries each playing player's pitches per remote key (`ChordPadKeys`, up to 8 players), the
  audio thread voices a remote key's chord for each of them (a `midi::PadVoices` per player) into a buffer per player,
  and each track's thru takes its player's buffer (`RenderChannel::padPlayer`); `chordPads.trigger` does the same
  through `midi.keyboard` `player`.
- **Voicings** (pp. 1376-1377): the selected player's voicing: the basic player's is the chord track's basic voicing
  (bass from C2, the chord from C3) moved by its Octave Offset, and each voicing is inverted by the pad's voicing. A pad
  with adaptive voicing takes the inversion nearest to the adaptive voicing reference pad's voicing (`chordPads.setPad`
  `reference`), as the chord track's adaptive voicings do; without a reference it plays its basic voicing. Changing a
  pad's voicing by hand turns its adaptive voicing off; locking a pad does too.
- **Assigning** (pp. 1356-1362): `chordPads.assign` takes chords as the chord editor's text input does, pitches
  (Assign from MIDI Input: the chord they make, as Create Chord Events recognizes it) or a `symbol` (the chord
  editor's buttons: root, type, tensions and bass, as `chordPads.get` gives each pad's), and "" removes an
  assignment.
  `chordPads.move` swaps two pads with their settings or copies one onto another; the adaptive voicing reference stays
  on its pad. `chordPads.fromChordTrack` assigns the chord track's chords, each once, in their order.
- **Pad modifiers** (pp. 1351-1352): `chordPads.modify` transposes the chosen pads, adds or takes away tensions (the
  type's ladder: major maj7, or 7 on the key's fifth degree, then 9 and 13; minor 7, 9, 11; the others 7) and steps
  through their voicings; `without` takes away the tensions it names, after the others, and a name that is no tension is
  an error, as an unknown chord is for `chordPads.assign`. Locked and unassigned pads stay as they are.
- **Root key** (pp. 1362-1365): `chordPads.set` `rootKey` changes the degrees only; with `transposePads` the assigned
  unlocked pads move with it, the nearer way.
- **Presets** (pp. 1370-1371): `chordPads.loadPreset` loads the scale-based presets major (Ionian), minor (Aeolian),
  dorian, phrygian, lydian, mixolydian and locrian, the triads on the scale's seven degrees on a root, which becomes the
  root key; `load` chooses chords and players, chords only or players only (the basic player without offset).
  `chordPads.savePreset` keeps the pads as a preset of the user's own in the user setting `chordPads.presets` (each
  pad's chord, voicing and adaptive voicing, the root key, the scale and the players, without their tracks, which are
  the project's, with the player mode and its pattern), which `chordPads.loadPreset` brings back pad by pad (the player
  mode and pattern with the players) and `chordPads.deletePreset` deletes; saving is no change to the project.
  `chordPads.presets` lists the scale-based presets, then the user's, the order in which Previous and Next Preset step
  (p. 1348). The pads keep the loaded preset's name (`preset`) and its scale (`scale`), which the degrees and the
  assistant's levels are in.
- **Enh. Shift** (p. 1363): with `flats`, each pad's `spelled` name has flats for the sharps of its notes (Db for C#,
  `chordpads::withFlats`); tensions such as #9 stay. Chord names themselves have one spelling.
- **Symbols** (p. 1390): each pad has its degree as a roman numeral (`degree`) and in the Nashville Number System
  (`nashville`: the degree as a number with `m` for minor, `°` for diminished and `+` for augmented, such as `2m`).
- **Playing and recording** (pp. 1366-1368): `chordPads.trigger` plays a pad, or an assistant's chord, until its off, as
  the chord pads' notes (`midi.keyboard` `chordPads`, [onscreen-keyboard.md](onscreen-keyboard.md)). Where they go is
  Chord Pad Output Mode (`outputMode`, p. 1347): on (the default), into every MIDI and instrument track that monitors or
  is record-enabled; off, only into those whose MIDI input is the chord pads (`channel.set` `midiInput` `chordPads`, the
  Inspector's Input Routing, p. 1367), which take nothing else and get the pads in either mode. While the transport
  records, a pad triggered with the mouse or a remote key puts its chord on a record-enabled chord track
  (`chord.setTrack` `recordEnable`) where the cursor is (p. 1368, `chordPads.recordChord`, an undo step for each chord).
  The audio engine keeps the pads' notes in a buffer of their own beside all MIDI inputs' and plays it into the tracks
  its thru list marks (`RenderChannel::padThru`). The tracks record what they play. The highest voice goes on MIDI
  channel 1, the next on channel 2 and so on, as the reference records pad chords. The off ends what the on played, even
  when the pad changed meanwhile. `chordPads.triggered` tells the UI, also about pads whose chords another one ended.
- **The pattern player mode** (pp. 1378-1380): with `mode` `pattern` the pads play their pattern
  (`chordPads.setPattern`) with the notes of the chord that plays instead of the chord: the pattern's notes are on the
  chord's voices, from the lowest (0, the bass) up, a voice beyond the chord an octave above a lower one. `setPattern`
  `part` takes a MIDI part, as a part dropped on the Player Mode section does: its distinct pitches are the voices (3 to
  5), its length the pattern's; `preset` takes one of GNUbase's patterns (Arpeggio Up and Down, Broken Chord, Eighths: a
  bar of four voices); `file` imports a MIDI file (Import from MIDI Loop): its notes on all its tracks, as long as its
  longest track. The pattern starts when the first chord comes, goes on at the tempo where the transport is, takes the
  next chord's notes as it comes and ends when no chord is held; `velocityFromKeyboard` plays the velocity the pad was
  triggered with (Velocity from MIDI Keyboard) instead of the pattern's. The audio thread plays it on each player's
  notes (`midi::PadPattern`), after Snap Playback to Musical Grid, so a snapped pattern starts on the grid.
- **The sections player mode** (pp. 1381-1385) and the Player Remote Control tab (p. 1389): with `mode` `sections` a
  pad's remote key chooses its chord and plays nothing; the section keys (`sectionKeys`, five, G2 to B2 by default) play
  its sections, the notes from the lowest up, one each, the rest to the top section or, with `spread`, spread over the
  five; `subsectionKeys` play the sections of `subsectionSections` moved by `subsectionOffsets` semitones. `sectionPlay`
  is the Custom Section Player Settings' Play Mode: `sections` (with the pad's key down), `chordPads` (a section key
  alone plays the pad triggered last) or `combination` (either first: section keys pressed before the pad key start with
  it, on its chord); the sections of one pad play together, also all at once (p. 1383), and `overlaps` is what a section
  of another pad does with them (p. 1382, `midi::PadVoices::on` with what to keep); `latchPads` (Latch Chord Pads) keeps
  the sections going after the pad's key goes up; `mutedSections` play nothing. The audio thread plays them for each
  playing player (`MidiPorts::playSection`). A section key released while `chordPads.listen` listens, or on the remote's
  input before another became it, is up: the remote keys' note-offs end what they play while it listens, and the keys
  held go when the remote's input changes. What the former input's keys hold ends then too, chords and sections alike,
  since their note-offs no longer come from the remote's input (#1571), and the pads whose keys were down are off, this
  mode's pad key too, once also when it still holds a chord it latched before the player mode changed (#1708), but not a
  pad whose remote key is a section key, which played no chord of it (#1652). `playerKeys` are Select/Mute Player's
  keys: the previous and the next player, and mute or unmute the selected one (`chordPads.setPlayer` `muted`; a muted
  player plays nothing). Pads triggered with the mouse play their whole chord in this mode.
- **Snap Playback to Musical Grid** (p. 1349): with `snapPlayback`, while the transport plays, the pads' note-ons wait
  for the next position of the quantize grid (`quantize.set`) on the audio thread (`midi::PadSnap`), and a note-off
  waits with its note-on, so a chord released before the grid position ends right after it starts. When the transport
  jumps, as at the cycle's end or by a locate, what waits plays at once, since the transport may never get to it. The
  notes are placed by the block's segments (`TransportBlock::segments`), so a note after a cycle's jump inside a block
  snaps after the cycle's start.
- **Overlaps, Latch Chords and Filter Notes** (pp. 1379, 1386): `midi::PadVoices` keeps which trigger (a pad, an
  audition, a remote key) holds which pitches; a pitch sounds once, on the channel of the voice that started it, until
  nobody holds it. A chord played over another treats the other's notes as `overlaps` says: `holdFirst` (the default:
  they go on until their own off, the shared ones don't start again), `legato` (they end but for the shared ones) or
  `stopFirst` (they all end, and the new chord's all start). With `latch` a pad plays until it is triggered again,
  and its off ends nothing. With `filterNotes` the remote keys of pads without a chord play nothing, instead of
  themselves.
- **Remote keys** (pp. 1385-1388): with `remote` on, notes from MIDI input ports on the keys from `remoteStart` to
  `remoteEnd` (C1 to B1 by default) play the pads' chords instead, the first key the first pad, at the note's
  velocity, the voices on channels as above. The render snapshot carries each key's pitches to the audio thread
  (`ChordPadKeys`), where `MidiPorts::take` maps the notes without allocating; a key's note-off ends the pitches its
  note-on played. Keys of unassigned pads and keys outside the range play themselves, and so do the on-screen
  keyboard's. The remote is off in a new project, so that low notes, such as drums from C1, play as they are until the
  user turns it on. The reference manual's pads have no such switch (p. 1386): GNUbase keeps it on purpose, since a
  remote that takes C1 to B1 from every MIDI input as soon as a project has chord pads would take those keys from
  every drum kit. The remote keys go through `midi::PadVoices` on the audio thread too, with the overlaps, latch and
  Filter Notes settings in `ChordPadKeys`, and play into the pads' buffer, so Chord Pad Output Mode routes them.
  `remotePort` picks the MIDI input the remote keys come from (p. 1386, its `midi.portSettings` key; the port's
  `chordPadPortHash` reaches the audio thread), also one outside all MIDI inputs; empty is all MIDI inputs.
- **What the remote keys did** reaches the command thread: the audio thread queues each key that triggered or released
  its pad, each chord modifier key and, while listening, each note (`MidiPorts::PadEvent`); the audio engine's cue
  thread posts them as `chordPads.remoteInput`, and offline `audio.render` runs it when it is done. It announces the
  pads with `chordPads.triggered` (`remote` true), so they light up (p. 1355); a key that goes up ends the pad it
  triggered, also when the remote's input or range changed meanwhile (#1708), and also when it played no notes, such as
  with the selected player muted or as the sections mode's pad key (#1740). With `latch`, a latched key's pad goes off
  when another key's chord ends its notes (`legato`, `stopFirst`), and a pad key that `chordPads.set` made a Select/Mute
  Player or chord modifier key while it was down ends its chord when it goes up (#1812). Each triggered and released
  event names the pad the audio thread lit (`pad`), so a range that `chordPads.set` moves before the command thread
  gets the event changes neither the pad that lights nor the chord recorded, and a key whose pad `padCount` removed
  meanwhile no longer counts as down for the chord modifiers. It records their chords on the chord track as above.
- **Chord modifiers** (p. 1387): with `modifiers`, the keys of `modifierKeys` (previous and next voicing, fewer and more
  tensions, transpose down and up; C2 to F2 by default) play nothing and change the pads whose remote keys are down,
  or else the pad triggered last, and with no pad's key down play that pad while they are down. The reference changes
  the selected pads; the engine has no pad selection, so it
  takes the pad that is played. Modify All Pad Voicings, Modify All Pad Tensions and Transpose All Pads
  (`controlSources`: aftertouch, pitchBend or a controller of `controlNumbers`) move all pads across the control's
  range, and a control at rest changes nothing: pitch bend from its middle, the voicings 3 inversions and the
  transposition 6 semitones either way; aftertouch and controllers from 0, up to 3 inversions and 6 semitones; the
  tensions from none to 3 more, with pitch bend from its middle up. The audio thread hands the control's value to the
  command thread (`PadEvent::Kind::Control`), which modifies the pads as one undo step per gesture (a merged
  `history.transaction`; a control's gesture ends after a second without its messages). How far the controls moved the
  pads is kept for each undo step they made, so after undo and redo the next move goes from where the pads are, and
  so is how far each pad followed: a pad with tensions takes fewer more, a voicing near the limit of 12 inversions
  fewer inversions, and on the way back each goes no further than it went and loses exactly the tensions the control
  added (`chordPads.modify` `without`), not its own, so a control at rest leaves the pads as they were
  (`ChordPadRemote::ControlSteps`). A pad whose chord changed another way than by the pad modifiers since, such as by
  `chordPads.assign`, starts again: the way back leaves it as it is (the history steps since the controls' last one
  say which). At rest, how far each pad followed and the tensions the control added start again, so that the next
  gesture moves every pad as far, and once the voicings control rests (not the other two), the pads it turned adaptive
  voicing off for have it again with their voicing, as part of the same undo step, so that they follow the reference
  pad again (#1571, #1574). The commands are registered by topic, in functions that stay below clang-tidy's function
  size limit (#1585).
- **Assign from MIDI Input and MIDI Learn** (pp. 1360, 1388): `chordPads.listen` `assign` (a pad) takes the next notes
  from the MIDI inputs, which play as they are meanwhile, and once they are all released assigns their chord
  (`chordPads.assign` `pitches`); `learn` `range` takes the next two keys as the remote range, `learn` with a
  modifier's name the next key as its key, `sectionKeys`, `subsectionKeys` and `playerKeys` the next keys as those
  keys one after another (p. 1389), and `modifyAllVoicings`, `modifyAllTensions` and `transposeAllPads` the next
  aftertouch, pitch bend or controller as what moves all pads (p. 1387; the audio thread reports it as
  `PadEvent::Kind::ControlInput`). While it listens (`midi.padListen`), no remote key triggers a pad.
  The chord editor's MIDI input is `chordPads.listen` too, with `chordEvent` ([chord-track.md](chord-track.md)).
  `chordPads.listening` and `chordPads.get` `listening` say what it listens for. A project made or loaded ends it, and
  starts the held pads, the pad triggered last and the controls' steps again.
- **Step input** (p. 1369): with `stepInput`, `chordPads.step` puts a pad's chord on the chord track at the start of
  the bar of the step position (`stepPosition`, ticks; the chord track is added if there is none) and moves the
  position to the next bar; with `moveInsert` the chord events from there on move a bar later first, without it a
  chord event already there gets the pad's chord. It finds the chord event at the bar's start in the chord track's
  time base, as `chord.add` compares them: in linear time base a bar's start in ticks doesn't always come back from
  its samples. Moved events go a bar on in ticks, and an event on a bar's start onto the next bar's start in the track's
  time base, whatever the tempo there. `chordPads.set` `stepBars` moves the position by bars, as Left and Right Arrow
  move the step input cursor. Moving the cursor is navigation, like moving the project cursor: a `chordPads.set` that
  changes only the step position adds no undo step, and undoing an edit leaves the cursor where it is, but an edit
  that moves it, such as a step, takes it back on undo (the history keeps it apart from the other settings, as it
  keeps the time format, `ProjectChange::stepPositionBefore`). Step input writes chords up to the bar the longest
  project ends in, at the project's tempo (`longestProjectTicks`: below 8 kHz as long as at 8 kHz, so that the ticks
  fit at any sample rate): the position goes from 0 to that bar's end, where a step at it leaves it, and a
  `stepPosition` past it is refused, or clamped in a project file; `stepBars` of any size stops at that bar's start,
  and a step from its end is refused. Move Insert refuses a step while a chord event to move lies past that end, so
  that moving it a bar on can't overflow.
- **Chord events onto pads** (`chordPads.fromChordTrack`, pp. 1337, 1361): Assign from Chord Track, or with `pad` and
  `events` the chord events dragged onto a pad, onto it and the unlocked pads after it.
- **Pads onto tracks** (p. 1370): `chordPads.toTrack` puts a pad's chord on the chord track, or its voicing in a MIDI
  part a bar long on a MIDI or instrument track.
- **The chord assistant** (pp. 1372-1375; the chord track's chord editor has it too, [chord-track.md](chord-track.md),
  with a key, `rootKey`, and the chord after the suggested one, `next`): `chordPads.assistant` with `kind` `list` suggests at most 24 chords after a
  reference chord (major, minor, diminished, 7, maj7 and m7 on every root); with `progressions`, each chord has up to
  three pairs of chords that can follow it, which its tooltip shows (p. 1325). Each has a level by how many of its notes
  are outside the scale of the loaded preset on the root key: 0 common (green), 1 adventurous (orange), 2 far (red).
  They come by level, the common ones first; of one level, `cadence` orders them by how strongly they follow (a fifth
  down, a fifth up, the relative chords, a second, a third, then by the distance on the circle of fifths), and
  `commonNotes` keeps those that share that many notes with it. With `cadence`, `cadenceType` (p. 1373) keeps the
  chords of one harmonic function in the key, by the scale degree of their root: `tonic` (I, iii, vi), `subdominant`
  (ii, IV) or `dominant` (V, vii); the reference manual names no types, so these are GNUbase's. `kind` `proximity`
  (the Proximity assistant, p. 1374) gives the same chords around the reference, at most 24, nearest first, each with
  its `distance`: how many of its notes the reference doesn't have, one more for a seventh (GNUbase's harmonic rules
  of proximity). `kind` `circle` gives the twelve major chords in
  fifths from the root key's (in minor, from its relative major's) and their relative minors, with the degrees of the
  key's chords in the Major/Minor choice's scale.

## UI

**Project > Show/Hide Chord Pads** (`window.chordPads`) shows the chord pads zone, a panel of the lower zone
(`ui::ChordPadsPanel`, `src/ui/chordpads.h`), or hides the lower zone while it shows. Its toolbar has Chord Pad Output
Mode, Step Input and Move Insert Mode, Snap Playback to Musical Grid, the root key with Transpose Pads, the presets (the
scale-based ones and the user's) with what to load, Load, Previous and Next Preset and Save Preset (a name field, Enter
saves), Assign from Chord Track, the velocity of mouse clicks, the pad remote control with its range, Show/Hide
Editor/Assistant and the buttons of four settings panes, one showing at a time under the toolbars (`.chord-pads-pane`):
Player Settings (the players, Add Player of a type, rename by Enter, Delete, and the Chord Voicing Style of a piano or
guitar player or the Octave Offset of a basic one, and the player's track), Player Mode (Plain Chords or Pattern; for
Pattern a preset, From Selected Part, which makes the event display's selected MIDI part the pattern, Import from MIDI
Loop, which asks for a MIDI file in a file dialog, Velocity from MIDI Keyboard and what pattern is loaded, or why the
last pattern wasn't set, such as a loop without 3 to 5 voices, until the pattern changes or another project opens; for
Plain Chords and Sections Overlaps and Filter Notes), Remote Settings (the MIDI Input, Latch Chords, MIDI Learn of the
range, Activate Chord Modifiers and their keys, and what moves all pads' voicings, tensions and transposition), Player
Remote (the sections mode's Play Mode, Latch Chord Pads, Spread, the section and subsection keys, offsets and sections,
the section mutes and the Select/Mute Player keys) and Display (`ui.chordPads`: the primary and secondary chord symbols,
note names, roman numerals or Nashville numbers; the keyboard layout, where the pads on black keys are `.black-key`,
with Number of Pads (`chordPads.set` `padCount`) and Start Note (`startNote`, the first pad's key in the layout; the
remote range stays as it is, which may need adjusting after a layout change, p. 1391), or the grid with its columns and
Number of Rows (as many pads as the rows of the columns hold); Show List Assistant Colors, Show Voicing Indicators and
Show Pattern Play Progress, a bar along a playing pad's bottom, `.chord-pad-progress`, that runs through the pattern in
the seconds it lasts at the project's tempo, `chordPads.get` `pattern.seconds`). The extended toolbar has Select All,
Open Chord Editor, Remove Assignment, Transpose Down/Up, Fewer/More Tensions, Previous/Next Voicing, Lock, Adaptive
Voicing, Adaptive Voicing Reference and Assign from MIDI Input, on the selected pads; a pad modifier button plays the
first selected pad's new chord while it is down (p. 1351); Lock and Adaptive Voicing on several pads are one undo step
(`history.transaction`). Each pad (`.chord-pad`) shows its primary and secondary chord symbols, its remote key and its
voicing (`.chord-pad-voicing`, p. 1353), with the state classes `.selected`, `.triggered` (also when a remote key plays
it), `.unassigned`, `.locked`, `.adaptive`, `.reference`, `.listening` (the red frame of Assign from MIDI Input, p.
1354) and the List assistant's `.level-0` to `.level-2` after the first selected pad's chord while the display settings
show them; in its upper right corner (`.chord-pad-indicators`) the adaptive voicing reference indicator
(`.chord-pad-reference`) shows, besides the reference pad's frame color, followed by the adaptive voicing indicator
(`.chord-pad-adaptive`) or the padlock (`.chord-pad-lock`) (pp. 1353-1354). A toolbar value the engine refuses, such as
a remote start above the end, goes back to the one the pads have.

- A press on a pad selects it (Ctrl adds or removes it) and plays it until the button goes up, also outside the panel;
  with step input on it also inserts its chord. Released over another pad, it swaps the two; with Alt it copies onto it.
- A double click on a pad, Open Chord Editor or Return opens the chord field (`#chord-pads-field`), where Enter assigns
  the chord typed. While the zone has the focus, Ctrl+A (Cmd+A) selects all pads, Delete and Backspace remove the
  selected pads' chords and Ctrl+Shift+L (Cmd+Shift+L) locks them (pp. 1351, 1362).
- The zone's keyboard (`#chord-pads-keyboard`, p. 1355), C0 to C6 at first, scrolls by keys as it is dragged left or
  right and shows fewer or more keys as it is dragged up or down; it shows the notes that sound (`.played`), the remote
  range (`.remote`), the section and subsection keys in the sections player mode (`.section`, brown), the chord
  modifiers' keys while they are active (`.modifier`) and the hovered pad's trigger key (`.hover`).
- Each key setting of the Remote Settings and Player Remote panes has its MIDI Learn button
  (`#chord-pads-learn-<target>`, `chordPads.listen` `learn`): the range, each chord modifier's key, what moves all
  pads' voicings, tensions and transposition, the section keys, the subsection keys and the Select/Mute Player keys
  (pp. 1386-1389). The button of what it listens for is lit; a click on it again stops listening. These buttons and
  Assign from MIDI Input show their click at once and go from what they show (#1851): until the engine has answered
  every `chordPads.listen` the panel sent, the panel shows what it asked for last, not the engine's
  `chordPads.listening` of an earlier click, so a second click before the first one's answer stops listening again.
  A panel built while the engine listens already shows it, from `chordPads.get`'s `listening` (#1896); it takes that
  only from a new read, so pads shown again after a preset was saved don't bring back what an older read said.
- The settings toggles (Output, Step, Insert, Flats, Snap, Remote, Lock, Adaptive, Reference,
  Keyboard Velocity, Filter Notes, Latch, Modifiers, Latch Pads, Spread and the sections' Mute) go from what they show
  and show their click at once as well (#1896): the panel lights them, and until the engine has answered every command
  of a toggle, it shows what the toggle sent last instead of the engine's reads, so a double click before the first
  answer turns it on and off again.
- The Inspector's Input Routing of a MIDI or instrument track chooses All MIDI Inputs, a single MIDI input port, Chord
  Pads or Not Connected (p. 1367, #641).
- The wheel over a pad: down the next voicing, up the previous one; with Shift it transposes, with Alt it changes the
  tensions. Over the root key it moves the key a semitone, with Transpose Pads as it says (p. 1364).
- With step input on, Left and Right Arrow move the step position a bar back or on wherever the focus is in the zone,
  such as on the Step Input button right after turning it on, except in its fields and menus, which take the keys
  (p. 1369), and with Ctrl, Shift, Alt or Cmd, where they are other key commands (Cmd+Left and Right nudge on
  macOS).
- With step input on, the event display shows the step input cursor (`.step-input-cursor`, a line with a handle in the
  ruler, `.step-input-handle`) at the step position (p. 1369).
- The Editor page of the assistant pane is the chord editor (pp. 1321, 1357): buttons for the root, the type, the
  tensions and the bass note (`.chord-editor-button`), the first selected pad's lit (`.checked`); a press assigns the
  chord it makes and plays it while the button is down. Enh. Shift's button on the toolbar (`flats`) spells the pads
  with flats.
- The assistant shows the List assistant's suggestions after the first selected pad's chord, colored by level
  (`.level-0` to `.level-2`), with an Algorithm menu, or the Circle of Fifths (outer and inner rings, the key's chords
  `.in-key`) with a Major/Minor menu, or the Proximity assistant: rows by distance (`.chord-proximity-row`), the
  farthest at the top, above the reference (`.chord-proximity-reference`). On the List page a Cadence Type menu goes
  with Cadence and a number field, how many notes the chords share, with Common Notes. A press auditions a chord; a double click assigns it to the first unassigned pad,
  and dropped on a pad it goes onto that one (pp. 1357-1359), whose frame is green while the chord is over it (the
  drop location, `.drop-target`, p. 1354); a context click assigns it to the first unassigned pad (p. 1375), and the
  last three auditioned show in bold (`.recent`). Only the answer to the latest question is drawn: one that arrives
  after the assistant drew the hint, the chord editor or another page, or asked again, is dropped (#1391).

## Checks

`tests/chordpads_tests.cpp`: presets, degrees in a preset's scale, Nashville numbers, Enh. Shift's spelling, the tension
ladder, inversions and the assistant's suggestions with their levels in a preset's scale; the default pads, assigning by
name and by pitches, the modifiers, locks, adaptive voicing with a reference, swapping and copying, undo with
`chordPads.changed`; the root key with and without Transpose Pads, presets with what they load, the user's own presets
saved, listed, loaded with their players and deleted, Assign from Chord Track and the pad count and remote range; piano
and guitar players in their styles, the selected player, removing players and a file from before the players; the List
and Circle of Fifths assistants in major and minor, the Proximity assistant and the cadence types; triggered pads played
into a monitoring track on one channel per voice, ended as they were played, and recorded; Chord Pad Output Mode with
the Chord Pads MIDI input; Overlaps, Latch Chords and Filter Notes; several players on several tracks; Snap Playback to
Musical Grid; the pattern player (`midi::PadPattern` on its own and with a MIDI part's pattern); the sections player
mode with its play modes, muted sections and subsections, and Select/Mute Player's keys; a dummy MIDI input's notes on
the remote keys playing the pads only while the remote is on, ended by their note-offs, lighting the pads, changing them
with the chord modifiers' keys and coming only from the chosen input; controls at rest changing nothing, a gesture per
undo step and the next move after undo going from where the pads are; Assign from MIDI Input and MIDI Learn, also of the
Player Remote Control tab's keys and of the controls, ended by another project; the sections mode's combination with
several section keys and Overlaps between the sections of two pads; section keys released while listening or on the
remote's input before; a pad with tensions and one near the voicing's limit back as before after a control's move, and
pitch bend below its middle, with a reference pad whose adaptive voicing comes back at the voicings control's rest only
and goes again with that rest's undo; a pad assigned anew while a control is away from its rest and one a pad modifier
changed meanwhile, the tensions control's way back in steps and after undo, and `chordPads.modify` `without`; what the
remote keys hold ended when the remote's input changes, with the pads they lit off, also with the range changed in the
same call and by a range change while a key is down, the sections mode's pad key that latched a chord before off once,
a pad lit with the selected player muted and the sections mode's pad keys going off with their keys, a key whose pad
`padCount` removed while it was down no longer down for the chord modifiers, and `chordPads.remoteInput`'s `pad`,
and no pad for a section key among the remote keys; Snap Playback after a jump back and after a cycle's jump inside a
block, on its own and through the audio engine; a player's track removed with its track and checked in a file; a user
preset with its player mode and pattern; chords recorded on the record-enabled chord track from the mouse and the remote
keys; step input with Move Insert Mode, at a bar's start, over a chord that is there and moved by bars, also on a chord
track in linear time base at a tempo whose bars start between samples and with Move Insert across a tempo change,
`stepBars` of any size and a step position past the longest project's end, cursor moves without undo steps and steps
undone with their chord, moved events, chord track and position, the step range at 8 kHz and in a project at 100 Hz and
Move Insert refused for a far event, and pads onto the chord track and a MIDI track; a file with no pads or a reference
below -1; and saving and loading.
`tests/keycommandsdialog_tests.cpp`: the key commands don't list `chordPads.trigger` without parameters.
`tests/inspector_tests.cpp`: the Inspector's Input Routing of an instrument track choosing the chord pads.
`tests/rtcheck_tests.cpp`: the remote keys for two players with Filter Notes, the chord modifiers and a control,
Snap Playback, the pattern player and the sections player mode pass the RT checker.
`tests/time_tests.cpp`: the tempo map at the largest ticks (#1391).
`tests/chordpads_ui_tests.cpp` drives the zone: shown and hidden from the Project menu's command, a pad held with the
mouse recorded on a record-enabled track, a chord typed after a double click, pads swapped by dragging, the extended
toolbar, the wheel with and without Shift, Select All with Remove Assignment past a locked pad, Load and the root key
with Transpose Pads, the assistant's suggestions, circle and proximity rows with a double click that assigns, the
cadence types and the chord editor's buttons, an answer for a page left before it arrived dropped, the padlock and
adaptive voicing indicators with Lock on two pads as one undo step and its undo, the reference indicator beside them
inside the pad and in its upper right corner, a refused remote start going back, the wheel over the root key, and Left
and Right with step input, on a pad and on the Step Input button, as no undo step, but not in the velocity field, the
chord field or the root key menu, or with Cmd; the toolbar's Output Mode, Snap and Enh. Shift and every settings pane
(players with their style, name and track, the player modes with a pattern preset, Overlaps, Filter Notes, Latch Chords,
the chord modifiers and their keys, MIDI Learn, the sections settings and keys, and the display settings with roman
numerals, Nashville numbers, voicing indicators and the grid); saving a preset and stepping through the presets; the
pads' key commands; a pad modifier button playing the pad while it is down, the keyboard's remote range, played notes
and hovered key, a pad lit by a remote key, a suggestion dropped onto a pad, the List assistant's colors and Assign from
MIDI Input's frame, a drop location's frame, the assistant's hint kept for a pad without a chord selected before an
answer came, every MIDI Learn button, MIDI Learn and Assign from MIDI Input clicked twice and on another target while
the engine is held (#1851), Latch, Lock and Mute clicked twice while the engine is held and MIDI Learn shown by a panel
opened while it listens (#1896), the section keys on the keyboard, Number of Pads, Start Note apart from the remote
range and Number of Rows, and Import from MIDI Loop with why a loop without 3 to 5 voices was refused, gone once the
pattern changes through the engine and with another project; a pad dropped onto an instrument track's lane and onto the
chord track; and the step input cursor in the event display. It also audits the pads, every settings pane, the chord
assistant and the chord editor in pseudo mode.

## Not yet

Choosing a MIDI loop in a media browser (Import from MIDI Loop asks in a file dialog) and a MIDI part dropped onto the
Player Mode section (From Selected Part does the same, p. 1379); the Chord Note Distribution beyond Spread; the chord
editor's own keyboard display and Activate MIDI Input (the zone's keyboard and Assign from MIDI Input do the same); the
Chord Assistant as a window of its own and the Circle of Fifths' context menu (a context click assigns at once); preset
attributes; and the reference indicator drawn as the reference manual's picture shows it (p. 1353: GNUbase shows a
square beside the dot).
