# Harmony voices

Audio > Generate Harmony Voices makes harmony voices from monophonic audio, such as a sung line (#184, reference manual
pp. 690-691): up to four copies of an audio event, soprano, alto, tenor and bass, each with its notes moved to the
voice's pitches, on new tracks. The notes are the copies' pitch segments, so they stay editable in the sample editor
([pitch-editing.md](pitch-editing.md)) and nothing is rendered to audio files.

## How it works

`event.generateHarmonyVoices` starts a cancellable job:

1. **Finding the notes** (`engine/analysis/pitch.h`). `pitchCurve` measures the pitch of the event's audio, its
   channels mixed, every 5 ms between 50 and 1200 Hz with the YIN method (de Cheveigné and Kawahara, 2002), on the
   audio averaged down to about 12 kHz. Silence, breath, consonants and chords have no pitch. `pitchSegments` makes
   notes of the curve: a note ends where the pitch does, or where the median of the pitch over 185 ms, which vibrato
   hardly moves, goes more than 0.6 semitones from the note's. What is too short for a note, such as the parts of a
   slide, belongs to the notes next to it: two notes with a slide between them meet in its middle. Audio without any
   note fails the job.
2. **Reduce Vibrato Strength** sets each segment's `straighten`: that much of its pitch curve, 0 to 1, is taken out
   when it plays, so that 100 % leaves a nearly level pitch. It straightens the whole segment, slides and all, as
   Straighten Curve does (p. 681): the halves of the slides at its ends are part of its curve, so at 100 % two notes
   with a slide between them meet in a step instead of a slide.
3. **Moving the notes** sets each segment's `shift`: by whole semitones from its pitch to the voice's pitch, which keeps
   the singer's intonation. What is between the notes, such as breath and consonants, and the timing stay as they are.
4. **The voices' clips** are copies of the event's clip, each sharing the original's media file, so the copy keeps its
   regions, hitpoints, fades, warp and offline processing. Its `pitchSegments` are the event's section's notes, at clip
   frames, instead of the original's. The original clip and its pitch segments stay as they are, and editing one voice's
   segments changes only that voice. The analysis uses the audio as it is, without the clip's pitch edits: flatten the
   event first to include them.
5. The internal edit `event.applyHarmonyVoices` adds the tracks, clip copies and events, as one undo step. It fails if
   the project changed while the job ran.

### The voices' pitches

| Voice | With a chord track | Without |
|---|---|---|
| Soprano | the highest note of the chord's voicing | 3 semitones up |
| Alto | the second highest | 3 semitones down |
| Tenor | the third highest | 6 semitones down |
| Bass | the lowest | 9 semitones down |

With chord events on the chord track ([chord-track.md](chord-track.md)), a note moves to its voice's pitch in the
voicing of the chord playing where the note's pitch is reached, as Single Voice maps the notes of MIDI tracks, with the
chord track's voicing settings and Shift Chords. That place is the first curve value within 50 cents of the note's pitch
(at its start without a curve), plus 50 ms or half of what is left of the note, whichever is less, so that a note sung a
little early or slid to belongs to its chord. The note's place on the timeline follows the clip's warp. Notes move by
whole semitones, which keeps the singer's intonation. A segment moves at most 24 semitones from its audio's pitch; where
a voice's pitch lies further off, the shift goes by octaves until it fits, so that the voice keeps its note of the
chord: a D5 over a C chord gives the bass a C, C4 rather than D3. Before the first chord event, under an undefined chord
and while the chord track is muted, the intervals without a chord track count.

### Following the chord track

Each voice track follows the chord track in Single Voice mode with its voice, soprano to bass, with the chord track's
voicings, so that the voices change when the chords change (reference manual pp. 690, 1340). Each note then plays at the
voice's note of the chord where its pitch is reached, the same place that chose the chord when it was generated, moved
by whole semitones to keep the singer's intonation and by octaves to stay within the 24 semitones the stretcher moves;
the segments' stored pitches stay as generated. Single Voice doesn't need the source chords: it follows a chord added
after the voices were generated, or one that replaces an undefined chord. Turning the track's follow off, or muting the
chord track, plays the stored segments.

An audio track follows the chord track only in Single Voice mode (`chord.follow`, p. 1340): each event plays its clip's
pitch segments at the voice's note of the chord where the segment's pitch is reached, keeping the singer's intonation
and the segment's curve edits ([chord-track.md](chord-track.md)). An event cut at its left edge inside a note takes the
chord no earlier than its start. In the Inspector's Chords section, audio tracks offer Off and Single Voice, with the
voice, This Track's Voicings and master; Live Input stays on MIDI and instrument tracks. An original track follows when
it is set to Single Voice, so its detected segments change with the chords too.

### The tracks

Each voice's track is a copy of the original's, with its channel settings, inserts and automation (`track.duplicate`),
but with none of its events, parts and track versions, right below it from soprano to bass. The event is a copy of the
original one, on the first lane, unlocked, outside its group and without its crossfade.

An audio event in an audio part and one on a frozen track are refused.

## UI

Audio > Generate Harmony Voices (`audio.generateHarmonyVoices`) is enabled with exactly one audio event selected, or in
the sample editor. It opens a modal dialog, whose options start with those last used:

```
#harmony-voices                 harmony-voices.rml, attribute events (the event)
  #harmony-voices-count         Number of Voices, 1 to 4
  #harmony-voices-vibrato       Reduce Vibrato Strength, 0 to 100 %
  #harmony-voices-open          Open Sample Editor after Completion
  #harmony-voices-message       the progress, or why it failed
  #harmony-voices-cancel, #harmony-voices-ok
```

The dialog stays open while the job runs, shows how far it is, and closes when it is done. Cancel stops the job.

## Checks

`tests/harmonyvoices_tests.cpp`: the pitch curve over the voice's range and at two sample rates, no notes in silence and
noise, a line with legato, a pause and vibrato split into its notes, slides between notes and alone, the four voices
without a chord track with their tracks, names, channel settings, clips sharing the source file and segments with their
shifts and curves, a render through the segments, one undo step, the voices over a chord progression on a stereo file of
another sample rate and with a muted chord track, the voices following later chord changes in Single Voice mode, an
audio track's pitch segments following Single Voice over a chord change, muted and under an undefined chord, a note too
far from its voice's pitch moving by octaves to the voice's note of the chord, under an undefined chord, with Shift
Chords, with a slide into the next chord, whose follow plays the stored shifts, and a note after a pause that starts on
a chord, Single Voice following a chord added after generation or replacing an undefined one, an event cut at its left
edge inside a note, flattening a following event to the pitch it plays, over a stretched clip, over the part of a clip
that an event plays, tracks with versions, the refusals, and jobs that are cancelled or that the project changes under.
`tests/hitpoints_tests.cpp` checks Close Gaps (Time Stretch) rendering a following track's pitch, and
`tests/channelformat_tests.cpp` merging refusing a following track whose notes move. `tests/harmonyvoices_ui_tests.cpp`:
the menu item and its dialog, its options in the command, what it keeps, the voices' segments in the sample editor
afterwards, a failure's message and Cancel. `tests/chordtrack_tests.cpp` checks audio tracks following only in Single
Voice, their settings saved and loaded, and `tests/chordtrack_ui_tests.cpp` the Inspector's Single Voice for an audio
track. `tests/localizeddialogs_ui_tests.cpp` audits the dialog in pseudo mode.

## Not yet

- The sample editor shows one event, so Open Sample Editor after Completion opens the first voice, not all of them with
  the original (p. 691).
- Notes shorter than about 90 ms go to their neighbours, and a note held over a chord change keeps the pitch of the
  chord it starts in.
- A slide too fast to have a pitch, such as an octave in 100 ms, keeps up to about 40 ms of the original in its
  middle, as a consonant does.
