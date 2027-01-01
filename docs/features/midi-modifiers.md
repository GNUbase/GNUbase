# MIDI modifiers

Settings of a MIDI or instrument track that change how its notes play, not the notes themselves (#134, reference manual pp. 1096, 1099–1102, 1107). They are the channel's `modifiers` in `channel.set` and `project.get`, so also the MCP tool `channel_set` and `gnubase.channel.set` in Lua, and they are saved in GNUbase's entry of the project file.

- **The settings** (`midi::Modifiers` in `src/engine/midi/modifiers.h`): `transpose` in semitones (-127 to 127), `velocityShift` added to MIDI 1.0 velocities (-127 to 127), `velocityCompression` and `lengthCompression` as `[numerator, denominator]` (each 1 to 16), two random generators `random` and two ranges `range`, and `bypass`, which plays the notes as they are. `channel.set` changes only what it is given, also within each generator and range (`random: [{}, {"target": "pitch"}]` changes the second one's target).
- **In what order:** a note is transposed and gets its random pitch; a note that ends up beyond 0 to 127 doesn't play. Its velocity is multiplied by the compression (rounded), then the shift and its random velocity are added, kept from 1 to 127; values above 1/1 with a negative shift expand the range of velocities, as on p. 1100. Then the ranges, first and second: `velocityLimit` moves velocities to the nearer end of the range, `velocityFilter` leaves out notes with velocities outside it, `noteLimit` moves pitches by octaves into it (a range narrower than an octave can leave a note on the far side), `noteFilter` leaves out notes with pitches outside it. Lengths are multiplied by the length compression, then get their random length, at least one tick; random positions move the start. While no velocity setting is on, velocities keep their 16 bits; otherwise the modifiers work in MIDI 1.0 velocities.
- **Random generators** (p. 1101) have a target, `off`, `position`, `pitch`, `velocity` or `length`, and a minimum and maximum, the minimum not above the maximum: positions and lengths in ticks up to a quarter note either way, pitches and velocities up to 127. Each note gets a value from the minimum to the maximum, chosen by a hash of its part's and its own id, so it plays the same way every time and rendering stays deterministic; a new target keeps the values that fit it. The inspector, switching a generator between a target in ticks (position, length) and one that isn't, keeps the numbers it shows instead, within the new target's limits, as ticks of 480 to a quarter note: Pitch -12 to 12 becomes Position -12 to 12. Two generators on one target add up.
- **The parts' notes:** the render snapshot (`compilePart` in `src/engine/document/rendersnapshot.cpp`) applies the modifiers to the notes of the track's parts, so the sequencer plays and chases the notes as modified, and the notes in the document, the editors and `project.get` stay as they are. A part plays only what lies in it: a note moved or lengthened is still cut at its part's end, one moved to or past the end doesn't play, and one moved before its part's start (or the project's) starts there, with its length. The manual doesn't say where such notes go; this keeps the part's start as its edge, as its end is. Poly pressure presses the key its note plays (`midi::PressedNotes`: of the part's notes of its pitch and channel, the one that sounds at its position, the latest started if several do) and goes nowhere if that note doesn't play, as live input's does; on a MIDI track with a MIDI channel of its own, which plays both on it, a note of the pitch on any channel. Poly pressure without such a note moves by the transposition (the track's, the part's and global), not through the drum map, the chord track or a sound slot, and doesn't play beyond 0 to 127. Bounce MIDI and Merge MIDI in Loop move it the same way when they write the transposition into the notes ([midi-functions.md](midi-functions.md), #2158). The MIDI sends before the modifiers get the pressure where the notes they get play.
- **A part's transpose and velocity** (p. 1107): `midiPart.set` `transpose` (semitones) and `velocity` (added to MIDI 1.0 velocities), each -127 to 127, add to the track's transpose and velocity shift for the part's notes, also while the track's modifiers are bypassed; a part that follows global transpose plays its transpose folded into that sum while Keep Transpose in Octave Range is on ([transpose.md](transpose.md), #896). `project.get` and `midiPart.changed` show them with the part. Parts glued together (`event.glue`) keep the first part's values; the notes of the others get the difference of what the two parts play them with written into them, so that they play as before — for the transpose the difference at each note's position, which the octave-range fold can make other than the parts' transpose difference. A note the difference would transpose beyond 0 to 127 can't, so the glue is refused. Velocities stay from 1 to 127: a note the difference pushes beyond that is stored at the end and plays that much softer or louder (a glue isn't refused for it, since a loud note in a quieter part is common). With a velocity compression other than 1/1 (and the modifiers not bypassed) the difference goes in divided by it, as the track compresses a stored velocity before it adds the part's: the notes keep their sound for the compression set at the glue, as near as its steps allow, while the velocity that needs stays from 1 to 127 (at 1/2 a note of 120 in a part 30 louder plays at 90, which a stored 180 would give; stored at 127, it plays at 64). Poly pressure moves with the note it presses, else by the difference at its own position; poly pressure the difference would move beyond 0 to 127 refuses the glue too. The glued notes get new ids, so random modifiers, play probability and velocity variance choose their values anew.
- **Live notes** (p. 1099): the track's sequencer applies them to the notes played into it (`midi.inject`, MIDI input with MIDI thru), with a random value per note for pitch and velocity; positions and lengths don't apply. It remembers where each note-on went, so its note-off and poly pressure go to the same note, also after the modifiers changed, and a note left out has its note-off left out too. A second note-on for a key that is still held goes where the modifiers send it this time; if that isn't where the first one went, the first one's note ends first, so that the key's one note-off leaves no note hanging; if the block has no room for that note-off, it goes out at the start of the next block. The MIDI recorder records what was played, before the modifiers. An instrument track's modifiers apply to its own notes; those of the MIDI tracks routed to it come with their own track's modifiers.
- **Hermode tuning** (pp. 1101–1103): `applyTuning` retunes the notes this track plays and `useForAnalysis` makes its
  notes the harmony the retuning follows; both are `channel.set` `modifiers` switches, on when `true`, and the track's
  bypass turns both off. `project.get`'s `hmtType` and `hmtDepth` ([project-setup.md](project-setup.md)) choose the mode
  and the overall degree of retuning (0 to 100 percent, default 100). Octaves are pure, so the offsets are solved
  directly for the pitch classes that sound, for any number of notes. When a note starts, the notes of tracks with Use
  for Analysis that sound then are tuned towards pure fifths and major and minor thirds, and those that still sound keep
  their offsets when a note ends: `reference` keeps them pure with the chord centered on equal temperament (their
  offsets sum to 0) when no analysis note stays at 0, `classic` equalizes them a little towards 12-tone equal
  temperament, `popJazz` also tunes the natural seventh of a dominant seventh (a major third above the root sounds too)
  or of a seventh that sounds alone (the root and seventh are the only pitch classes sounding), counting it only against
  its root and leaving out its other intervals, and `baroque` adapts from the offsets of the harmony heard before,
  before the depth scales them. Each note stays within 50 cents of equal temperament, and `hmtDepth` scales the offsets.
  Analysis notes whose track has no Apply Tuning stay at 0 cents and give the others their reference; a note that
  applies tuning without being analyzed follows the analyzed notes. Tracks that another track's solo silences still
  contribute their notes to the analysis, unless they are muted or disabled. The retuning reaches instruments as each
  note's Tuning note expression, added to the tuning the note has of its own (drawn or played), at its start and
  whenever a note that starts changes the harmony, so notes stay where they are in the project, the editors and
  `project.get`. Notes played into a track live are retuned on a track that has both switches, once per offset after all
  its note-ons, from its held notes and added to their own tuning; cross-track live analysis isn't in yet.
- **Freeze MIDI Modifiers** (pp. 1103–1104, #737): `midi.freezeModifiers` (`midi::freezeModifiers`) writes what the
  parts of MIDI and instrument tracks play into the parts, as Merge MIDI in Loop writes it with Include Inserts
  ([midi-functions.md](midi-functions.md)), and sets back what played it, one undo step: the track's delay
  ([playback.md](playback.md), #3101) to 0, the modifiers to their defaults, the inserts below the divider to off, and
  the program and bank to none, which become a program change at the start of the first part that plays unless that part
  plays one there on the same channel; the parts' transpose and velocity to 0; and the notes' play probability and
  velocity variance (pp. 1171, 1173), of which the notes that play on the first pass stay. So the parts sound the same,
  except in a few cases: the inserts are frozen with their slots' values, not their automation, and MIDI sends with Pre
  get the frozen notes from then on instead of the unmodified ones; on a track that follows the chord track, a note can
  play another pitch where no stored pitch makes the chord there play the old one; and what a track delay adds (below).
  The parts keep their root keys and Global Transpose settings, except one whose notes then don't fit 0 to 127, which
  becomes Independent; pattern events become ordinary parts and shared copies leave their copies, as the random values
  differ by part. Muted parts are frozen too, as the manual applies the settings to the events on the track, and stay
  muted. Hermode tuning's Apply Tuning and Use for Analysis stay on and aren't counted as something to freeze. Bypassed
  modifiers and inserts, the MIDI sends and parts without anything to freeze stay as they are, and so do events that
  don't play: those outside their part, the notes of the drum map's muted sounds, and with inserts the muted ones. A
  controller ramp stays one, but the inserts play its values, so with them it becomes the steps that playback sends. A
  controller that quantizing moved along with a note still goes back with it by Reset Quantize. A frozen track
  (`track.freeze`) is refused. MIDI > Freeze MIDI Modifiers (`midi.freezeModifiersSelected`) freezes the selected
  tracks.
  - **The track's delay** (p. 1104, #3101) goes into the notes and controllers, through the tempo map, before the inserts play them, as in playback: they lie where they played, at any tempo. A part moves along with its events, so what the delay moves past its old edges still plays and nothing beyond its end starts to; for the user this shows as a part off the grid by the delay. A part doesn't move to before the project's start: notes that a negative delay holds there are written there with their length and in the order they played, and of the controllers the last of each kind (`midi::startAtZero`). The part gets longer where such notes, or what the inserts play, would end past it. A controller ramp from before the project's start, and poly pressure's ramps, become the steps playback sends. A layer's own delay stays, as it plays its layered instrument's source's notes.
  - **What can sound different** with a delay: on a track that follows the chord track, a note that the delay carries across a chord change, as the chord there may have no pitch that plays as before. Near the project's start: notes that a negative delay holds there all play with the last direction and dynamics event held there, also those that came before it; where notes of one pitch or controllers of one kind from several parts are held there by a negative delay, their order across the parts isn't kept, and a layer with a positive delay of its own plays them later by it. The chord track's acoustic feedback on the track loses the delay.
- **In the app** (pp. 1099–1102, 1107): the inspector's MIDI Modifiers section shows a MIDI or instrument track's
  modifiers and changes them, with Apply Tuning and Use for Analysis in its Hermode Tuning part; range fields for the
  pitch modes show and take note names from C-2 to G8 ([inspector.md](inspector.md)), and the info line shows the
  selected MIDI parts' Transpose and Velocity ([inspector.md](inspector.md)).

## Not yet

Link groups passing the modifiers on; cross-track live analysis of Hermode tuning; Hermode tuning's VST 2 fallback,
which retunes every plain MIDI instrument on each keystroke (p. 1103); Render in Place not analyzing the tracks its
render leaves out of the project, so a rendered track's Hermode tuning can differ from playback.

## Checks

`tests/midimodifiers_tests.cpp`: each setting by itself through `midi::modifyNote` and `midi::modifyLength` (transpose,
velocity shift and compression, length compression, random values within their limits and the same for a seed, each
range mode, the ranges' order and bypass), the note a poly pressure event presses; `channel.set` and `project.get` with
undo, what it refuses, and saving and loading, with a part's transpose and velocity; a part's transpose and velocity
added to the track's, also bypassed, with undo; the notes of a part in the render snapshot for each setting, random
positions and lengths that stay the same when the snapshot is compiled again, and notes injected live, with a note-off
after the transpose changed and a note a range leaves out; a second note-on for a held key, to the same note and to
another one; a note a random position moves before its part's start; poly pressure on a modified part's notes, on a key
no note holds, on a note left out and beyond 127; glued parts with different transposes and velocities, with velocities
pushed beyond 1 to 127, with a velocity compression and bypassed, with poly pressure, also where the octave-range fold
changes the parts' difference between a note and its pressure, and a glue refused for a note or for poly pressure; poly
pressure bounced from a transposed part and merged with and without Include Inserts, also on a note a range leaves out;
poly pressure and a CC for MIDI sends before the modifiers, and poly pressure on a track with a MIDI channel. Freeze
MIDI Modifiers: two parts with modifiers, random values, a part's transpose and velocity and poly pressure sounding the
same after it, also a muted part once it is unmuted, a note outside its part staying, nothing left to freeze and one
undo step; an insert below the divider played into the part and switched off, one above it left on and a muted note
kept; at a tempo where the part starts between two samples, no event before its start and a frozen note still editable;
a controller ramp through an insert; the notes of a muted drum sound and their poly pressure kept; a note's quantized
controller reset with it; a shared copy and a pattern event with notes before their start; play probability and velocity
variance of the first pass, and the program and bank as a program change, also next to one that the part has on another
stored channel; bypassed modifiers kept, and the refusals. `tests/trackdelay_tests.cpp`: Freeze MIDI Modifiers with
delays of either sign on MIDI and instrument tracks, musical and linear, across a tempo jump and ramp: the same notes,
controllers, ramps, poly pressure and expressions in the render snapshot and the same samples, with events at both edges
of two parts and at the project's start; through modifiers and an arpeggiator; notes of one pitch held at the project's
start, and what an arpeggiator plays from a note held there, a release phase cut at the part's end and notes between two
samples; a muted note's length across a tempo change; a layer's delay; and Reset Quantize after it.
`tests/midimodifiers_tests.cpp` also checks Hermode tuning: the offsets of pure fifths, thirds and natural sevenths, the
modes, depth, limits, analysis-only and apply-only notes, Baroque's previous harmony, Pop Jazz's dominant, minor
seventh, sixth, suspended, added and ninth chords, Reference's centered, order-independent offsets and more than 32
notes; a project where a track analyzes and another applies tuning, in the render snapshot as Tuning expression points,
also when both apply tuning, with depth, bypass, undo, saving, a note's own tuning added, held notes unchanged when one
ends, and solo-silenced analyzed tracks; and notes played into a track live, retuned with their pitch bends, their own
tuning added, and held notes unchanged when one is released.
`tests/midifunctions_ui_tests.cpp`: MIDI > Freeze MIDI Modifiers on the selected track.
`tests/articulationmaps_tests.cpp`: the sends before the modifiers get the sound slots' key switches and controllers.
`tests/midi_tests.cpp`: a held live note that a second note-on ends in a full block, at the start of the next one.
`tests/inspector_tests.cpp` drives the inspector's section, Apply Tuning and Use for Analysis, a random generator
switched from Pitch to Position, Length and back to Velocity with its limits, the range fields' note names and numbers,
and the info line's fields ([inspector.md](inspector.md)).
