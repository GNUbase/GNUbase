# Audio pitch editing

Changing the notes of monophonic audio, such as a sung line, without rendering it (#183, reference manual pp. 659-689).
A clip's audio is analyzed into **segments**, one for each note. Segments move up and down, snap to semitones or a
scale, get their pitch curve tilted, rotated, straightened or warped in time, their formants shifted, their volume
changed or muted, and every event of the clip plays them all at once.

## In the document

A clip's `pitchSegments` (`ClipPitchSegment` in `document.h`), by start, never overlapping:

| Field | What it is |
|---|---|
| `start`, `end` | The clip frames of the note. What is between segments, such as breath, consonants and pauses, is a gap |
| `pitch` | The pitch of its audio, a MIDI note with fractions: the median where it is steady, around which vibrato moves |
| `curve` | How far the audio's pitch is from `pitch`, in cents: values about 10 ms apart, evenly spaced from start to end. Where the audio has no pitch, the value before goes on |
| `shift` | The semitones it plays higher, with fractions, up to 24 either way. It plays at `pitch + shift` |
| `straighten`, `straightenFrom`, `straightenTo` | How much of the curve is taken out, 0 to 1, and the range of the segment it applies to, as fractions of its length from its start to its end: 0 and 1 by default |
| `tiltStart`, `tiltEnd` | The semitones the curve is tilted up at its start and its end, up to 24 either way; both 0 by default. A tilt changes one end's side of the anchor, and rotating the curve changes both |
| `anchor` | Where tilting and rotating pivot, as a fraction of the segment from its start to its end: 0.5 (its center) by default |
| `formant` | How far its formants are shifted, in percent from -100 to 100, without changing its pitch or timing: 0 leaves them as they are, 100 shifts them an octave up (pp. 684-685) |
| `volume` | How much its level changes, in dB from -24 to 24; 0 leaves it as it is (p. 685) |
| `muted` | Whether it is silent, whatever its volume is (p. 685) |

The first three are the analysis, the rest are the edits; resetting sets these to 0 and the straighten range to 0 and
1, while the anchor stays until it is set again. The curve's values have no positions of their own, so that they follow
the segment when its audio is moved or conformed to another sample rate.

They belong to the clip, like hitpoints and warp markers, so events that share a clip share its pitch edits, and undo,
copies of the clip and track presets keep them. They are saved with the clip in `gnubase.json`, `curve` as one text with
spaces between the values, as a song's vocals have ten thousands of them. A clip without segments has no
`pitchSegments` there. Loading leaves out segments that don't fit the clip. `project.xml` has no place for them, so
another DAWproject application plays the audio without them; `event.flatten` puts them into the audio.

A clip's `pitchBypass` plays its events as their audio is, without the pitch, formant and volume changes, so that they
can be compared with the original (p. 660); the changes stay stored. It is saved with the clip only when it is on, and
`event.flatten` while it is on renders the audio without them.

When the audio moves inside the file, as with the sample editor's Cut, Paste and Insert Silence, an offline process that
changes the length, or a conversion to another sample rate, the segments move with it as regions do.

## Finding the notes

`clip.detectPitch` starts a job that reads the event's section of the clip, its channels mixed, and finds the notes as
harmony voices do ([harmony-voices.md](harmony-voices.md#how-it-works), `engine/analysis/pitch.h`): the YIN method every
5 ms between 50 and 1200 Hz, then a note as long as the median of the pitch, which vibrato hardly moves, stays. Its
result goes to `clip.setPitchSegments`, one undo step, in place of the segments in the section analyzed; other parts of
the clip keep theirs with their edits. The job fails if it finds no note, or if the clip is gone or has another file by
then. Pitches more than 7 semitones from the note's are left out of the curve: a slide between two notes is cut in its
middle, so what is further off is a harmonic taken for the pitch.

## Engine commands

Each edit is one undo step and emits `clip.changed`. They take a `clip`, or an `event` that plays it, and `segments`, the
starts of the segments to change, by default all; each returns the clip's segments.

| Command | What it does | Reference |
|---|---|---|
| `clip.detectPitch` | Finds the notes of the event's section, or of `start` to `end` (a job) | pp. 662-663, 686 |
| `clip.setPitchSegments` | Sets the segments: the job's result, or some from elsewhere | |
| `clip.getPitchSegments` | Lists them | |
| `clip.movePitchSegments` | Moves them by `semitones`; `snap` is the Pitch Snap Mode: `absolute` ends on a semitone, `relative` moves by whole semitones and keeps the deviation in cents, `off` moves freely; with `scale`, or `chordTrackMode` at each segment's place on the chord track (which needs `event`), each ends on the nearest pitch of the scale or chord track, or with `next` on the next pitch in the direction of `semitones` | pp. 674-675, 677-679 |
| `clip.quantizePitchSegments` | Moves them `amount` percent of the way to the nearest semitone, pitch of a `scale`, or pitch of the chord track (`chordTrackMode`, with `event`): Quantize Pitches | pp. 676-677 |
| `clip.straightenPitchSegments` | Sets how much of the curve is taken out, `amount` percent; `from` and `to`, fractions of the segment, limit it to that range | pp. 681-682 |
| `clip.tiltPitchSegments` | Tilts the curve's start or end (`edge`) by `semitones`, pivoting at its anchor | p. 680 |
| `clip.rotatePitchSegments` | Rotates the curve around its anchor: the `edge` dragged moves by `semitones`, the other end the opposite way in proportion | p. 681 |
| `clip.setPitchSegmentAnchor` | Moves the tilt/rotate `anchor` along the segment, 0 to 1; 0.5 without it resets it to the center | p. 680 |
| `clip.setPitchSegmentFormant` | Sets the formants of the chosen segments, `percent` from -100 to 100, 100 an octave up; added to the clip's `formantShift` | pp. 684-685 |
| `clip.setPitchSegmentVolume` | Sets their volume, `volume` in dB from -24 to 24 | p. 685 |
| `clip.setPitchSegmentMute` | Mutes or unmutes them, `muted` | p. 685 |
| `clip.setPitchBypass` | Bypasses the clip's pitch, formant and volume changes while `bypass` is true | p. 660 |
| `clip.warpPitchSegments` | Moves one segment's start or end (`edge`) in time by `frames` clip frames through the clip's free warp markers, anchoring its neighbour | pp. 682-683 |
| `clip.resetPitchSegments` | Takes back the pitch changes, the curve changes, the formant shift changes, the volume changes, the warp changes or all of them | p. 686 |
| `clip.splitPitchSegments` | Splits the chosen segments that span frame `at` into two notes meeting there | p. 669 |
| `clip.gluePitchSegments` | Joins one chosen segment to the next one (default) or with `direction` `previous` to the one before it, or several contiguous chosen segments into one; the first's edits stay | p. 670 |
| `clip.deletePitchSegments` | Deletes them, so they play as their audio does | p. 670 |
| `clip.resizePitchSegments` | Moves one segment's `start` and/or `end` in clip frames, stopping at the clip's bounds and its neighbours | p. 671 |
| `clip.extractMidi` | Extracts a MIDI part from an event's pitch segments, with `pitchMode`, `pitchBendRange`, `volumeMode`, `velocity` and `controller`, to a `track`, a new MIDI track or the `clipboard` | pp. 687-689 |

Splitting, gluing and resizing recalculate a segment's `pitch` as the median of the stored pitches and curves of the
pieces over it and its `curve` from that. Splitting also divides the `shift`, `tiltStart`, `tiltEnd`, `anchor` and
straighten range between the halves, so that the tilt and shift play as before and the straighten range covers the
same part of the audio; gluing and resizing keep the edits as they are. No audio is read: a part added to a segment
carries its first or last value on, and a gap between glued segments the previous one's last value. A curve holds its
values at most 7 semitones from the segment's pitch, so gluing notes further apart than that and splitting them again
gives the far one at most 7 semitones from the merged pitch. `clip.detectPitch` with `start` and `end` finds the pitch
of such a stretch anew.

Warping a segment writes the clip's free warp markers (`clip.addWarpMarker`): one at the edge moved, to where it plays
now, and anchors on the current map at the segment's other end and at the adjacent segment's outer end, so that the
segment and that neighbour stretch or squeeze between them. `clip.resetPitchSegments` with `what` `warp` removes the
markers that warp the chosen segments, and those on the map at segment boundaries, which no longer bend it; `all` does
that too. A marker whose target is its position warps nothing and stays. Undo and redo and saving and loading cover
both, as for the other pitch edits.

`clip.extractMidi` makes a MIDI part from the segments of an audio event: one note per segment where it plays, at the
nearest semitone to its pitch and shift, over the event's whole section. `pitchMode` `notes` (the default) writes only
the notes; `staticPitchBend` sets a pitch bend at each note to its segment's pitch; `continuousPitchBend` writes pitch
bends along each segment's curve; `noteExpressionPitchBend` and `noteExpressionTuning` put that curve into each note's
`pitchBend` or `tuning` expression instead. `pitchBendRange`, 1 to 24 semitones (default 2), sets the range the bends
use. `volumeMode` `fixed` (default) gives every note `velocity` (0 to 1, default 100/127); `dynamic` gives each note a
velocity from its audio's level; `controller` writes a control change curve of the audio's level (controller 0 to 127,
default 7), and `noteExpressionController` and `noteExpressionVolume` put that level into each note's `cc<number>` or
`volume` expression. The level is the audio's RMS in 10 ms windows, times the segment's volume or mute. The destination
is `track`, a MIDI or instrument track where earlier extractions are replaced, none, a new MIDI track named after the
clip, or `clipboard`, the range clipboard with no undo step.

## The Scale Assistant

The Scale Assistant (pp. 661, 671-673, 677-679) is view state shared by the sample editor and the MIDI editors, so the
editor scale is the same in both: `editor.get` and `editor.set` of every MIDI editor view, and `sampleEditor.get` and
`sampleEditor.set`, take and return `useEditorScale`, `scale` (`root`, 0 for C, and `type`, as `midi.transpose` has it),
`useChordTrack`, `chordTrackMode` (`chords`, `scales` or `chordsAndScales`, both), `showScaleNoteGuides` and
`snapPitchEditing`. `useEditorScale` and `useChordTrack` exclude each other, and turning one on turns the other off.
`scaleAssistant.changed` announces the settings whenever either editor changes them; like the rest of a view they are
no undo steps, not saved, and back at their defaults once another project opens.

`scaleAssistant.suggestions` (a query) suggests scales for the analyzed pitches: the pitch classes of an audio `event`'s
pitch segments, of the `segments` named or of all those the event plays, or of `notes`, MIDI pitches with fractions. It
returns the scales whose notes hold as many of them as any scale does, up to twelve, in the order of the scale types
and roots: `suggestions`, each with its `root`, `type` and `name`, and `count`. `editor.get` also lists
`scaleSuggestions` in its view, for the selected notes or for all notes of the editable parts while none is selected.
`sampleEditor.get` lists `scaleGuides`, the pitch classes the active scale or the chord track allows over clip frames:
each a span `{start, end, notes}`, the editor scale throughout, or the chord track's events at their places. Where the
chord track has no event of the kind, it allows nothing there. A chord event's contribution is its chord's notes, its
scale's the scale event's while Automatic Scales is off, else its chord's automatic scale, an undefined chord and no
scale event giving none; `chordsAndScales` takes both.

`clip.quantizePitchSegments` with `scale` or `chordTrackMode` moves the chosen segments to the nearest pitch of the
scale or of the chord track at each segment's place, which takes `event`, the audio event that places the clip in the
project: the Pitch Snap Mode's `relative` keeps their deviation in cents from the semitone they are nearest to and
`absolute` puts them on the pitch. `clip.movePitchSegments` with either and a `snap` other than `off` ends each moved
segment on the nearest pitch of the scale or chord track, as Snap Pitch Editing does; with `next` true, as the arrow
keys send it, each goes to the next pitch of the scale or chord track in the direction of `semitones`, keeping its cents
with `relative`. A segment where the chord track has no event of the kind stays as it moved.

## Playback

Pitch edits play in real time through the warp reader, as musical mode and global transposition do
([warp.md](warp.md#playback)); nothing is rendered beforehand. An event with an edited segment in its section gets a
media entry of its own in the render snapshot, with a pitch map (`withPitchEdits` in `pitchsegments.cpp`), a formant
map (`withFormantEdits`) and a gain map (`withGainEdits`):

- A point where each edited segment starts and one where it ends. `dsp::WarpReader` starts over there with a crossfade
  of 5 ms, so each note is exactly in place, whatever the shift does to the stretcher's latency. Segments that follow
  each other and move alike play on without that, unless their formants differ.
- In a segment whose curve is straightened, tilted or rotated, a point about every 5 ms with the shift and that curve
  edit (`PitchPoint::glide`). The reader doesn't start over there: it sets the stretcher's pitch a chunk of its output
  ahead (with the spectral presets its latency), where a pitch set is heard from. Measured on a voice with 0.8
  semitones of vibrato, that leaves 0.03 semitones (RMS) with the Quality preset, 0.04 to 0.07 with Efficient, Solo and
  Spectral; 5 ms earlier or later leave two to three times as much. The stretcher's latency goes with the pitch, so the
  note is in time at its middle pitch and a few milliseconds off where its curve is semitones from that.
- A formant point at each segment's start and back to zero at its end (`FormantPoint`) shifts the stretcher's formant
  envelope on top of the clip's own `formantShift`. Presets that can't shift formants on their own (drums, plucked,
  pads, vocals, mix and solo) play with Quality instead while a segment shifts its formants.
- A gain point (`GainPoint`) multiplies the reader's output by each segment's volume, zero when muted, with ramps of
  5 ms around its boundaries; outside the segments it leaves the audio as it is.
- Global transposition and the event's own Transpose add to it.

The clip's algorithm preset plays them (`clip.setWarp`), Quality by default, with formants kept, so that a moved voice
still sounds like the same singer. The reference switches to its Solo algorithm on a pitch change (pp. 675-677). GNUbase
keeps the clip's preset: Quality follows a voice's pitch at least as closely as Solo (see above), and another preset
would also change how the clip's warp sounds, in every event of it. The disk threads do the work, so the audio thread
reads finished frames, and renders are bit-identical for any number of threads. While the clip's `pitchBypass` is on,
its events play as they would without the segments, with only the clip's warp and global transposition. An event
without edited segments in its section plays the file as it is.

`event.flatten` renders the edits into a new file, exactly as they play, with the warp.

## In the UI

The sample editor's inspector ([sample-editor.md](sample-editor.md)) has a Pitch section, with the Scale Assistant's
controls under its own heading:

```
#se-pitch-bypass       Bypass Changes, .checked while the clip's pitch, formant and volume changes are bypassed
#se-edit-pitch         Edit Pitch, .checked while on; finds the notes if the event has none; the editor gets .edit-pitch
#se-pitch-snap         Pitch Snap Mode: menu#se-pitch-snap-menu with a menuitem[pitch-snap] per mode
#se-pitch-quantize     Correct Pitch: the selected segments, or all, to the nearest semitone
#se-pitch-straighten   Straighten Curve, a value field in percent, of the selected segments, or all
#se-pitch-formant      Shift Formant, a slider in percent from -100 to 100, of the selected segments, or all
#se-pitch-volume       Volume, a slider in dB from -24 to 24, of the selected segments, or all
#se-pitch-mute         Mute, .checked while all the selected segments are muted; a click mutes or unmutes them
#se-pitch-reset        Reset, a menu#se-pitch-reset-menu with a menuitem[pitch-reset] for pitch, curve, formant,
                       volume, warp and all
#se-pitch-analyze      Reanalyze Audio
#se-pitch-extract      Extract MIDI, which opens .se-extract-options: buttons[extract-pitch-mode] and
                       buttons[extract-volume-mode] (each .checked), #se-extract-bend-range, #se-extract-velocity,
                       #se-extract-controller, buttons[extract-destination], #se-extract-ok and #se-extract-cancel
#se-scale-use-editor   Use Editor Scale; .checked while on
#se-scale-root         the Editor Scale's root, menu #se-scale-root-menu with a menuitem[scale-root] per pitch class
#se-scale-type         its type, menu #se-scale-type-menu with a menuitem[scale-type] per scale type
#se-scale-suggestions  Scale Suggestions, showing the count; menu #se-scale-suggestions-menu with a
                       menuitem[scale-suggestion-root][scale-suggestion-type] per suggestion, disabled without any
#se-scale-use-chord    Use Chord Track; .checked while on
#se-scale-chord-mode   Chord Track Mode, menu #se-scale-chord-mode-menu with a menuitem[chord-track-mode] for
                       chords, scales and chordsAndScales
#se-scale-guides       Show Scale Note Guides; .checked while on
#se-scale-snap         Snap Pitch Editing; .checked while on
#se-scale-quantize     Quantize Pitches, disabled while Use Editor Scale and Use Chord Track are off
.se-pitch              over the waveform while Edit Pitch is on
  .se-pitch-guides     the Scale Assistant's guides: an .se-outside.se-pitch-guide on each pitch the active scale
                       or chord track does not allow, behind the segments
  .se-pitch-segment[segment]   at the pitch it plays; .selected, .edited, .dragged; .se-pitch-name its note and cents
    .se-pitch-tilt[edge]       its upper start or end, which a drag tilts, and Alt and a drag rotates
    .se-pitch-range[edge]      where straightening starts or ends, which a drag sets along its upper edge
    .se-pitch-anchor           its tilt/rotate anchor, which a drag moves along its upper edge
    .se-pitch-resize[edge]     its start or end, which a drag warps in time and Alt and a drag resizes
    .se-pitch-split            along its bottom edge, where a click splits it
    .se-pitch-glue[direction]  its bottom left or right corner, which glues it to the segment before or after
  curve.se-pitch-curve         the pitch curves of the segments as they play, with their tilt and straighten range
```

The waveform is dimmed meanwhile.

The Scale Assistant's section shows the shared settings: Use Editor Scale and the Editor Scale's root and type menus,
Scale Suggestions with the count of suggestions for the selected segments, or all of the event's while none is selected,
the same count and list the engine suggests, Use Chord Track, Chord Track Mode, Show Scale Note Guides and Snap Pitch
Editing. Choosing a suggestion sets the editor scale, and the fields show it. With Show Scale Note Guides on while Edit
Pitch is on, the display shades the pitches that do not belong to the active scale or chord track (pp. 661, 671-673);
Show Scale Note Guides and Snap Pitch Editing stay as set while the Scale Assistant is off. With Snap Pitch Editing on,
a drag snaps each moved segment to the nearest pitch of the active scale or of the chord track at its place, while the
Up and Down arrow keys go to the next pitch of the scale or of the chord track in their direction, both taking the Pitch
Snap Mode into account (pp. 678-679); the preview and the committed move agree. With Snap Pitch Editing off, drags and
the arrow keys move freely or by the Pitch Snap Mode. Quantize Pitches moves the selected segments, or all, to the
nearest pitches of the active scale or chord track, keeping cents with the Pitch Snap Mode's Relative (p. 677). The
editor follows the other editors: a change made through `editor.set` of a MIDI editor reaches the sample editor's
display and fields, and one made here reaches the MIDI editors' views.

The display's height covers the pitches the event's segments have and play, at least two octaves. A click selects a
segment, with Shift one more or one less, and a click beside them none; turning Edit Pitch off or opening another event
selects none either. A drag moves the segment pressed and the others selected with it up or down by the Pitch Snap Mode;
during the drag, or from its start, Shift means Off, Ctrl (Cmd) Absolute and Alt Relative (p. 674). The Up and Down
arrow keys move them by a semitone, with Shift by a cent, and Left and Right select the segment before or after. The
Shift Formant slider sets the formant shift of the selected segments, or all, in percent, the Volume slider their
volume in dB, and the Mute button mutes them, or unmutes them if all are muted (pp. 684-685); Bypass Changes plays the
clip as it is while .checked (p. 660). Extract MIDI opens its dialog (pp. 687-689): a Pitch Extraction Mode, the
Pitchbend Range, a Volume Mode, Velocity and Controller values, and the destination (First Selected Track, New MIDI
Track or Project Clipboard); OK runs `clip.extractMidi` and Cancel closes it.
While the mouse is over a segment its controls show (p. 667), though not on segments narrower than 40 dp: its bottom
edge splits it at the frame clicked, or Alt and a click anywhere on it does (p. 669); its bottom corners glue it to the
previous or next segment, or the selected contiguous segments into one (p. 670); and its ends, with Alt and a drag, move
its start or end, stopping at its neighbours and the clip's bounds, and the segment previews its new extent meanwhile
(p. 671). The split and glue controls take at most a third of a segment's height, so that its middle stays clear in a
low display, and they act on release only if the mouse was not dragged and Shift, Ctrl and Cmd are not held. Backspace
(Delete) removes the selected segments (p. 670), and a resized segment stays selected. A drag of a segment's tilt
control tilts that end of the curve by the semitones the drag goes up or down (p. 680); Alt and a drag rotates the
curve around its anchor instead (p. 681), for the selected segments. The anchor's control sits above the upper edge,
between the tilt controls, moves to the fraction of the segment where the drag is, and Alt and a click resets it to the
centre (p. 680). The range's controls lie inside the segment from their places at its ends, moving where straightening
starts or ends, for all the segments selected (p. 682). A drag of a segment's start or end warps it in time by the
frames dragged, through the clip's warp markers, and its stored extent stays as it is (pp. 682-683); the drag stops
within the clip, the neighbour's outer end and the clip's stretch preset's real-time range, and the editor shows the
engine's message when it refuses the warp; Alt and a drag resizes it instead (p. 671). The Reset menu's Reset Pitch
Changes, Reset Pitch Curve Changes, Reset Formant Shift Changes, Reset Volume Changes, Reset Warp Changes and Reset
All Changes reset the selected segments, or all, as their names say (p. 686). The curve shows the pitch each segment's
audio plays, with its tilt, rotation and straighten range; the display's height covers the pitches they play with their
tilts. Beside the segments the tools work as before. Edit Pitch, Free Warp and Edit Hitpoints exclude each other.

## Not yet

- Reading the audio for the part a segment grows over, where no segment covered it: its edge value goes on instead.
  `clip.detectPitch` with `start` and `end` finds the pitch of such a stretch anew.
- The Straighten Pitch Curve smart control on a segment (p. 681); the inspector's Straighten Curve field sets it.
- The Key Editor's Scale Assistant controls and guides (pp. 1201-1210): the editor scale and the other settings are
  shared through `editor.get` and `editor.set`, and the key editor's view suggests scales for its notes through
  `scaleSuggestions`.
- Correct Pitch as an amount (p. 676) in the UI; the command takes it.
- Key commands for the Pitch Snap Mode and for Correct Pitch (pp. 674, 677).
- MIDI input and step input, Acoustic Feedback, the MIDI reference track, segment colors, the piano keyboard beside the
  display, the smart controls' pop-up menu and their other controls (pp. 659-668, 674-676, 683). The segment's controls
  for splitting, gluing, resizing, warping, tilting, rotating, the anchor and the straighten range show while the mouse
  is over it.
- The Shift Formant, Volume and Mute smart controls on a segment (pp. 667-668, 684-685); the inspector sets them.
- Edit > Mute for the selected segments (p. 685); the inspector's Mute button sets it.
- Extract MIDI for a clip opened from the Pool, whose part goes to the project's start (p. 689); `clip.extractMidi`
  takes the clip's event.
- Registered (RPN) and assignable (NRPN) controllers for the extracted volume controller curve (p. 688); `controller`
  takes a MIDI 1.0 control change 0 to 127.
- Notes shorter than about 90 ms go to their neighbours.
- Offline processes that change the pitch or reverse the audio leave the segments' pitches and curves as they were:
  reanalyze the audio after them. Auditioning in the sample editor plays the clip without pitch edits, as without warp.

## Checks

`tests/pitchsegments_tests.cpp`: a pitch map that glides, whatever the blocks it is read in and after a seek; the map
made of segments, alone and with transposition, and with tilt, rotation and a straighten range; the notes found with
their curves, in a section, with undo; the job returned while it runs, cancelled, and refused by a removed clip and
another project; moving with each snap mode, stepping to the next pitch of a scale and the chord track, quantizing to
semitones, scales and the chord track, and snapping moves to scales and the chord track; the Scale Assistant's shared
settings in the editor and sample editor views, suggestions for notes, segments and selections, refused settings, and
the guides of the editor scale and each chord track mode; splitting, gluing, deleting and resizing segments with their
pitches recalculated from the stored curves across notes, their edits kept and bounded by their neighbours and the clip;
splitting a tilted and partially straightened note without changing how it plays; tilting and rotating around the
anchor, straightening a range and resetting the curve; formant shifts, volumes and mutes with their resets and values
out of range refused; their playback, on a plain clip and on a warped clip at rounded segment boundaries, including a
render with bypass playing the clip as it was; extracting MIDI in each pitch and volume mode, the earlier extraction
replaced and the clipboard taking it with no undo step; warping segment starts and ends through the clip's warp markers
with the neighbour anchored, Reset Warp Changes for a selection leaving markers that moved nothing and a neutral anchor
on a neighbour's map, and Reset All Changes removing warp markers; a render in tune and in time, the same on 1, 2 and 8
threads, transposed, flattened and reset, and an event without an edited note as it was; pitch edits through warp
markers; saving and loading; segments following inserted silence; and segments from elsewhere refused.
`tests/pitchsegments_ui_tests.cpp`: the Pitch section and the gestures, with the modifier keys; splitting at a segment's
bottom edge and with Alt and a click, gluing it to its neighbours and the selected segments, resizing its ends within
the clip and its neighbours, warping an end in time and Reset Warp Changes, the range controls inside their segment and
the anchor above it, a warp stopping at the neighbour's outer end and a refused warp's message, the selection kept after
resizing a start, deleting with Backspace, tilting, rotating, moving the anchor and setting the straighten range, Bypass
Changes, the Shift Formant and Volume sliders, Mute and their resets, the Extract MIDI dialog and its choice of modes,
the curve drawn with tilt and range, the controls' height, clicks and drags in a low display, the controls shown on
hover, the Scale Assistant's shared editor scale with the MIDI editors, the editor scale's suggestions, the chord track
as a scale, the guides, Quantize Pitches, Snap Pitch Editing and the arrow keys stepping through the scale and the chord
track, and the pointers over the controls and with Alt. Segments of a conformed file are tested in `pool_tests.cpp`,
Close Gaps (Time Stretch) of a slice with pitch edits in `hitpoints_tests.cpp`, merging refusing them in
`channelformat_tests.cpp`, and harmony voices without them in `harmonyvoices_tests.cpp`.
