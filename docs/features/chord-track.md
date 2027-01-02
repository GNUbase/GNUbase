# Chord track

Chord functions (#173, #933, #939, reference manual pp. 165, 1319-1345): the chord track with its chord and scale
events, voicings and voicing libraries, converting chord events to MIDI, MIDI tracks that follow the chord track,
Live Input, chord events made from MIDI, from audio and from a recording, Map to Chord Track, Assign Voices to Notes,
auditioning chord events, the chord editor with the Chord Assistant, and the Musical Scale Setup (#3372).

## Engine

- **Music theory** (`engine/midi/harmony.h`): a chord (`midi::ChordSymbol`) has a root, a type (maj, min, dim, aug,
  sus2, sus4), tensions (6, 7, maj7, b9, 9, #9, 11, #11, b13, 13) and a bass note. `parseChord` takes what the chord
  editor's text input takes (p. 1322): such as `Cmaj7`, `Dm7(9)`, `G7(b9,b13)`, `C/E`, `Bbsus4`, `Cm7b5` or
  `C7sus4` (a seventh before `sus`, as commonly spelled, or after it); 9, 11 and 13 bring the seventh unless after
  `add`, `maj` or a sixth or seventh. `chordName` gives the name the events show and `parseChord` takes back, with
  sharps, a sus chord's seventh before `sus` (`C7sus4`); an undefined chord is `X`. Scales are the transpose
  function's (`midi::Scale`) named like `D dorian`, with the scales of altered chords: lydian dominant, mixolydian b6,
  phrygian dominant, altered and the two diminished scales (half-whole, whole-half). Each chord has an automatic
  scale: its family's (major, mixolydian with the seventh, lydian with #11, minor, dorian with the seventh or sixth,
  melodic minor with maj7, locrian, the whole-half diminished scale for dim7, whole tone), or, if that misses some of
  the chord's notes, the scale of its family that holds the most of them (#939): `C7(#11)` lydian dominant,
  `G7(b13)` mixolydian b6, `E7(b9)` phrygian dominant, `G7(#9)` half-whole diminished, `Dm7(b9)` phrygian.
- **Musical scales** (`midi.scales`, pp. 1331-1332, #3372): the factory scales and the user's own, each with its name,
  pitches above the root and whether the lists of scales offer it. The user setting `midi.scales` holds what the user
  changed, for the whole application: `own` scales (a name, pitches and `use`), the `unused` factory ones, the factory
  ones `removed` from the setup and the lists, and the factory ones `changed`: another name, other notes or both. What
  takes a scale type takes the user's scales by name too: scale events, `midi.transpose`, `clip.quantizePitchSegments`
  and the rule editor's rules. A factory scale's new notes count wherever it plays, also among the automatic scales, but
  for the chord pads' degrees, which are the modes' seven. Its own name stays what projects and answers have
  (`midi.scales` has the new one as `title`) and keeps finding it once it is renamed or removed, unlike the reference's
  (p. 1332), so that no project loses a factory scale; the commands take the new name too.
   `ProjectModel::setScales` hands them to `midi::setUserScales`, which keeps them for the process;
  the audio threads read their notes from atomics. A change is heard at once and is no edit of the project. Of scales with
  the same name the first counts, a factory scale before the user's. A project saves only names: a scale that was removed
  or renamed is not found again, and its scale events are left out when the project loads; so is an input transformer's
  module that transposes to it, with a warning.
- **The chord track** (`TrackType::Chord`, `"chord"`) has no channel, stays at the top level and is there at most once.
  Its events and settings are `Project::chords`; removing the track removes them. Switching its time base and changing
  the sample rate keep the events where they are, as for markers.
- **Chord and scale events**: a position in the track's time base and a chord, or a scale. Each plays from its position
  to the next of its kind, in timeline order, at most one of a kind per position. `chord.add` (default: the cursor and
  an undefined chord, as the draw tool adds them; adds the chord track if there is none), `chord.set` and
  `chord.remove` are undo steps; `chord.changed` announces every change with what `chord.get` returns: each chord
  event with its scale and voicing (`pitches`), and for events made from audio the audio event (`audioEvent`) and the
  chords detected there (`detected`).
- **A chord event's own voicing** (`chord.set` `voicing`, p. 1333, #3372): the inversion of its voicing in the chord
  track's library, -12 to 12, 0 as the library has it, each step moving the lowest upper note an octave up or the
  highest an octave down, as the chord pads' voicings do, as far as the notes stay MIDI notes. A note goes on by octaves
  while another upper note has its pitch, and the bass note goes down by octaves to stay the lowest, so that the voices
  keep their number and order. With Adaptive Voicings only the first chord's can change: it plays inverted and the
  others take the inversions nearest to it, whatever voicings they had. The chords a following track's notes were played over (`follow` `source`) keep the voicing too, so
  that a part from Chords to MIDI plays as it is. A track whose own voicings are another library's plays without them.
- **Settings** (`chord.setTrack`, pp. 165, 1333): Automatic Scales (`automaticScales`, on by default: a chord event's
  scale is its chord's; off, the scale event playing there, or the chord's before the first), Adaptive Voicings
  (`adaptiveVoicings`), the voicing library (`voicing`), Shift Chords (`shiftChords`, ticks, at most a quarter note
  either way: a negative shift lets each chord event take the notes played that much before it), Mute Chord Track
  (`mute`: no track follows it, no Live Input, no auditioning), Show Scales (`showScales`), Record Enable
  (`recordEnable`), Select Track for Auditioning (`audition`, a MIDI or instrument track), Acoustic Feedback
  (`acousticFeedback`) and Resolve Display Conflicts (`resolveDisplayConflicts`, p. 166).
- **Voicings** (pp. 1333-1335, `midi::voiceChord`): the library `basic` puts the bass note (or root) in the octave from
  C2, the chord's notes above it in root position from C3, moved by the Octave Offset (`octaveOffset`, -3 to 3).
  Adaptive voicings take the inversion of the upper notes, from E2 to C5, that moves them the least from the chord
  before. `piano` has the styles (the library subset, `style`) triads, triads with maj9 (the major ninth instead of
  the root), triads with maj9 and min9 (a diminished triad with the minor ninth), 4-note chords without the root, 4-note
  chords without root and fifth (open jazz) and 5-note chords with the ninth, and the Custom Voicing panel's options:
  Add Root Note (`addRoot`, from `lowestRoot`), Duplicate Root (`duplicateRoot`), Fatten Up (`fattenUp`, the lowest
  upper note an octave higher) and the range of the upper notes (`lowest`, `highest`). `guitar` voices chords as
  shapes on a guitar in standard tuning within four frets and open strings, on strings next to each other: triads and
  4-note chords on four to six strings with the bass note lowest, 3-string triads and modern jazz (third, seventh and
  tensions, root and fifth where they fit); the lowest position with the most strings, adaptive the nearest shape.
- **Chords to MIDI** (`chord.toMidi`, p. 1336): a new MIDI part on a MIDI or instrument track with each chord's voicing
  from its event to the next one, the last one a bar long from where it starts. With `events` only those (chord
  events dragged onto a track); without, all of them, and the track follows the chord track with Voicings.
- **Chord events onto a chord generator** (`chord.toEffect`, p. 1336, #3372): the events' voicings as the chords of
  single keys of a chord generator in one of a track's MIDI insert or send slots, the first on `key` and the others on
  the keys after it, each chord once, and not if a key that the events don't take has it already; `remap` takes the chords there away first ([midi-effects.md](midi-effects.md)).
- **Follow Chord Track** (`chord.follow`, pp. 1337-1341): a MIDI or instrument track's mode, `off`, `chordsAndScales`,
  `chords`, `scales`, `rootNotes`, `voicings` or `singleVoice` (one voice of the new chord's voicing, `voice`: soprano,
  alto, tenor or bass), and its source: the chords its notes were played over. Single Voice doesn't need the source: the
  voice of the new chord plays wherever the chord track has a chord. An audio track follows only in `singleVoice`: its
  events' pitch segments play at the voice's note of the chord where each segment's pitch is reached, the first curve
  value within 50 cents of its pitch (its start without a curve) plus 50 ms or half of what is left, whichever is less,
  and no earlier than the event's start, keeping the intonation and within 24 semitones by octaves; `sync` `analyze` and
  `liveInput` need a MIDI or instrument track. `sync` sets the source as the Follow Chord Track dialog does: `direct`
  (Follow Directly, the default the first time: the chord track as it is), `analyze` (Analyze Chords: the chords of the
  track's MIDI notes) or `known` with `chord` (Apply a Known Chord). This Track's Voicings (`voicings`): the chord
  track's or a library's. Start Voicing (`startVoicing`, p. 1335), with Voicings: the inversion, -12 to 12, of the track's
  first chord, on top of the chord event's own; with Adaptive Voicings the following chords take the voicings nearest to
  it. A Single Voice track with a `master` takes the master track's voicings. The settings are the
  chord track's, in `chord.get` `follow`, saved with it; they go when their track goes, with undo bringing them back,
  and a duplicated track takes its original's.
- **Live Input** (`chord.follow` `liveInput`, p. 1338): `chords` or `scales` moves the notes played into a MIDI or
  instrument track to the nearest note (down on a tie) of the chord or scale playing at the transport position. The
  render snapshot carries the chord track's pitch classes by position to the audio thread (`RenderChannel::liveInput`,
  `LiveHarmony`), where the sequencer maps each note-on without allocating; its note-off ends what it played, once no
  other held key plays that note too.
- **Create Chord Events** (`chord.fromMidi`, pp. 1342-1343): chord events from the MIDI notes of parts or tracks.
  Wherever the sounding notes change, the chord they make (at least three pitch classes that a chord type on one of
  them holds, the others as tensions; the fewest tensions, then the lowest note as the root) becomes a chord event if
  it differs from the one before. Include Bass Notes (`includeBass`), Include Tensions (`includeTensions`), Detect
  Arpeggios (`detectArpeggios`: a note sounds on to the end of its bar, and the chord starts where its first note in
  the bar does), Interpret Sustain Pedal (`sustainPedal`: a note that ends while controller 64 is down lasts until it
  is let up) and Ignore Notes Shorter Than (`minLength`, ticks). The chord events within the notes' range are replaced.
- **Chord events from audio** (`chord.fromAudio`, pp. 1343-1344): each quarter note of an audio event is matched against
  the triads, sus chords and sevenths on every root by the strength of its pitch classes (from the power spectrum,
  100 Hz to 4 kHz); a quarter note whose chord differs from the one before starts a chord event, silence makes none.
  The audio is what the event plays in that quarter note, through its clip's warp ([warp.md](warp.md), #2975).
  The events keep the audio event and the five chords that fit best (`detected`), as the chord assistant's Detected
  tab lists them, and replace the chord events within the audio event. Once the audio event is removed, `chord.get`
  lists neither, until undo brings the audio event back.
- **Recording chord events** (p. 1345): with the chord track record-enabled, a recording's notes (`recording.add`)
  make chord events as Create Chord Events does, each take's (a cycle recording's lap) replacing those over it, take
  after take, so that laps don't mix and the last lap that recorded notes wins. The notes come from the MIDI and
  instrument tracks that record and, while the chord track is record-enabled, from those that only monitor: the
  recorder records their input too (`MidiRecordTrack::chordsOnly`), and `recording.add` takes it (`chordsOnly`) for
  chord events only, without a part. That input also stays in the track's retrospective buffer, marked as recorded
  (`Retrospective::recorded`), so that a recording that starts within the MIDI record catch range of the one before
  doesn't catch it again. Inserting the buffer (`midi.insertRetrospective`) is no recording of the chord track: it
  makes no chord events (`recording.add` `chordEvents` false), so what was edited on the chord track in between stays.
- **Map to Chord Track** (`chord.map`, p. 1341): moves the notes of parts to the chord track's chords for good, by a
  follow mode: each part's own chords (C where none are found) map to the chord events playing at each note.
- **Assign Voices to Notes** (`chord.assignVoices`, p. 1342): moves each note to the nearest pitch of the voicing of
  the chord event playing at its start and assigns it that voicing's voice, 0 soprano (the highest) to 3 bass (the
  lowest), as `note.voice` (`note.set` takes it too); the key editor's info line shows and changes it, and the Voice
  event colors of the MIDI editors show it ([colors.md](colors.md)).
- **MIDI input for a chord event** (`chordPads.listen` `chordEvent`, p. 1322, #3372): the event gets each chord
  recognized in the notes from the MIDI inputs, once they are all let go, until something else listens, it is turned off
  or the event is removed. It shares the chord pads' listening ([chord-pads.md](chord-pads.md)).
- **Auditioning** (`chord.audition`, pp. 1329-1330): plays a chord event's voicing, a scale event's notes or a chord on
  the audition track as if from its MIDI input (`midi.inject`), until `on` false; a frozen audition track takes no MIDI,
  so it is refused there. The held chord's note-offs are only skipped once its channel is no longer an unfrozen MIDI or
  instrument track's (a frozen track takes no MIDI); if they can't be sent otherwise (too much MIDI waits for the
  device), the command fails and the chord stays held for the next call to end. With Acoustic Feedback the render
  snapshot also plays the chord events' voicings on the audition track (`renderChordTrack`), each to the next, the last
  a bar long, on the track's MIDI channel if it is a MIDI track set to one, where auditioning plays too
  ([mixer.md](mixer.md)).
- **The project file** keeps all of it in GNUbase's entry. It is read as the commands would make it (#939): unknown
  chords are undefined, unknown scales and events before the project start are left out, an unknown follow mode is
  `off` (it would otherwise play like Chords), and other unknown settings are their defaults.

## Playback

The render snapshot maps each note of a track that follows the chord track (`ChordFollower`, `document/chordtrack.h`,
made once per track) before the MIDI modifiers and global transposition: from the source harmony at the note's start to
the chord event playing there (with Shift Chords, at the note's start minus the shift), the source's chords with their
automatic scales and the track's voicings. Every mode but Voicings and Single Voice first moves the pitch by the step
between the roots, the nearer way (-5 to 6 semitones); Root Notes stops there, Chords moves it to the nearest note of
the new chord and Scales to the nearest note of the new scale (down on a tie). Chords & Scales keeps chord notes the
same chord notes (root, third and so on) and the others the same degree of the new scale, as the transpose function's
scale correction does. Voicings plays the voice of the new voicing that the pitch is of the old one, in the same octave;
a pitch outside the old voicing maps as Chords does. Single Voice plays its voice of the new voicing, and it doesn't
need the source chords. An audio track that follows in Single Voice maps each pitch segment of its events' clips at the
segment's chord frame (`segmentChordFrame`: the first curve value within 50 cents of its pitch plus 50 ms or half of
what is left, whichever is less, and no earlier than the event's start), keeping the segment's intonation in cents and
its curve edits, moved to the voice's note of the chord and by octaves to stay within the 24 semitones the stretcher
moves ([pitch-editing.md](pitch-editing.md), [harmony-voices.md](harmony-voices.md)). The same played clip
(`playedClip`) serves `event.flatten` and Close Gaps (Time Stretch), which render the follow's pitch, and merging mono
tracks refuses events whose follow moves them. Nothing moves before the first chord event, over an undefined chord, on a
drum-mapped track or while the chord track is muted. The notes and segments themselves stay as they are.

## UI

- **The chord track's lane** (`ui::GlobalEventLane` with `LaneKind::Chord`, `src/ui/transposetrack.h`, shared with the
  transpose track's lane) shows each chord event's chord from its position (`.chord-row`, `.chord-event`, `.detected`
  for events made from audio): the draw tool adds an undefined chord at the nearest bar and opens it for typing
  (Define Chord by Text Input, p. 1322), a double click opens the chord editor with it (p. 1321), a drag moves it to the
  nearest bar and the erase tool removes it. With Acoustic Feedback and a track for auditioning, a press on an event auditions it while the
  button is down. A press selects the event (`.selected`), which deselects what else the project window has selected;
  with Ctrl (Cmd) or Shift it adds or removes the event, and a click on one of several leaves only that one. A drag of a selected event moves all selected by as much, in one
  undo step, none before the project start, and Delete removes them. Dropped on a MIDI or instrument track's lane, they
  stay and make a MIDI part there (`chord.toMidi`, p. 1336); dropped on a chord generator's control panel in the
  Inspector, they go onto its keys from the one under the mouse (`chord.toEffect`, with Alt in place of its chords), and
  dropped on a chord pad onto it and the unlocked pads after it (`chordPads.fromChordTrack` with `pad`, p. 1337). What is
  under the mouse gets them as the event `chorddrop` (`ui::g_chordDrop`), also in the Inspector and the chord pads in
  windows of their own (`AppUi::dropLaneEvents`). MIDI parts and audio events dropped on the
  chord track stay too and make chord events there, as Create Chord Events does (pp. 1342-1344). With Resolve Display Conflicts, a name that would lie over the one before it goes
  into a row below, as many rows as the lane is high enough for; the text field opens in its event's row.
- **The scale lane** (`LaneKind::Scale`, `.scale-row`, `.scale-event`) shows the scale events in the lower half of the
  chord track's lane while Show Scales is on, the chord events in the upper half; the draw tool adds a C major scale
  event to type over (such as `D dorian`), and it opens, drags, erases and auditions as the chord lane does. Scales have
  the names the user gave them.
- **The track list's chord track controls** (`ui.trackControls` `chord`): Record Enable (`chordRecord`), Mute Chord
  Track (`chordMute`), Resolve Display Conflicts (`resolveDisplayConflicts`), Show Scales (`showScales`), Switch Time
  Base and Select Track for Auditioning (`chordAudition`).
- **The info line** shows the chord or scale event selected on its lane ([inspector.md](inspector.md)): its position, a
  chord event's chord, as the text input takes it, and own Voicing, which can only change for the first chord while
  Adaptive Voicings is on (p. 1333), and a scale event's root note and type (p. 1331), from the scales in use. An edit
  goes to every selected event; a new position moves them by as much.
- **The chord editor** (`ui::ChordEditorPanel`, `src/ui/chordassistant.h`, pp. 1321-1329, #3372) is a panel of the lower
  zone, `chordEditor`, whose tab is hidden until Project > Chord Track > Show/Hide Chord Editor (`window.chordEditor`)
  shows it. It is for the chord event selected on the lane: Go to Previous and Next Chord select another, and Add Chord,
  while the last one is selected, adds an undefined one at the next bar and selects it. A press on a chord assigns it to
  the event (`chord.set`) and, with Acoustic Feedback and a track for auditioning, plays it until the button goes up. Its
  pages share their looks and what they show with the chord pads' assistant (`chordassistant::`,
  `chordPads.assistant`, [chord-pads.md](chord-pads.md)):
  - **Editor**: the chord definition buttons for the root note, type, tensions and bass note; the keyboard display with
    the notes of the event's voicing; the text field, where Enter assigns the chord typed and Tab also goes on to the next
    event, or adds one after the last (p. 1322), with the text there selected to type over; and Activate MIDI Input,
    which follows the selection and ends when the panel is hidden.
  - **List** and **Proximity**: suggestions after the defined chord before the event, the reference; the List
    assistant's Algorithm and Cadence Type, or with Common Notes how many notes the chords share. For an undefined event
    between two chords, Reference can be Previous & Next Chord (`next`): suggestions that lead to the next chord too.
    Both rate the chords in the chord pads' root key and scale; only the Circle of Fifths uses the panel's own key.
  - **Circle of Fifths**: a context click on a chord makes it the key (Use as Origin); the key is the panel's own, C
    major at first, not the chord pads' root key.
  - **Detected** (p. 1328), only for events made from audio: the audio event's name and the chords detected in it, the
    most likely first. Highlight Suggestions from List Tab colors those that the List assistant suggests.
  - A suggestion's tooltip has up to three **progressions** that go on from it (p. 1325, `chordPads.assistant`
    `progressions`), such as G - C - F: the chords that follow it most strongly, each with the one that follows that.
  - **A scale event** selected on the scale lane shows here instead (p. 1331): a button or a key of the keyboard chooses
    its root note, a button one of the scales in use, and the keyboard shows the scale's notes. Previous and Next select
    the other scale events.
- **Add Track** has Chord, once per project: a second one is refused with the engine's message.
- **Project > Chord Track**: Chords to MIDI (`track.chordsToMidiSelected`: `chord.toMidi` onto the first selected MIDI
  or instrument track), Create Chord Events (`track.createChordEventsSelected`: `chord.fromAudio` from audio events, and
  `chord.fromMidi` from MIDI parts with the options of the Create Chord Events dialog, `create-chord-events.rml`), Map
  to Chord Track (`track.mapToChordTrackSelected`, with the mapping mode of `map-to-chord-track.rml`) and Assign Voices
  to Notes (`track.assignVoicesSelected`). They take the selected MIDI parts and audio events (pp. 1341-1344), or with
  none selected those of the selected tracks; audio events in audio parts never count (p. 1344), and selected audio
  parts are a selection of nothing, not a reason to fall back to the tracks. Both dialogs take their titles, labels,
  buttons and mapping modes from the string table (`chordTrack.*`, [localization.md](localization.md)).
- **The Musical Scale Setup** (`musical-scales.rml`, pp. 1331-1332, #3372), Project > Chord Track > Set up Musical
  Scales (`window.musicalScales`): every scale with Use, which the info line and the Transpose Setup dialog go by, its name
  and its notes from C on a keyboard, which can both be changed; Add Scale and Remove Scale; Preview
  Scale, which plays it up to the octave on the first selected MIDI or instrument track, which must be record-enabled;
  whether another scale has its notes or its name; and Factory Defaults, which asks first if it takes away scales that
  the user added, changed or removed. Every change is saved at once. A factory scale whose name is cleared has its own
  again.
- **The Follow Chord Track dialog** (`follow-chord-track.rml`, p. 1341, #3372): the first time a mode is chosen for a
  track in the Inspector, that is, while `chord.follow` has no source for it, it asks what the track's notes were played
  over: Follow Directly, Analyze Chords (not for audio tracks) or Apply a Known Chord with its root note and type
  (`chord.follow` `sync`). OK sends the mode with it, Cancel leaves the track as it was.
- **The Inspector's Chords section** has a MIDI or instrument track's Follow Chord Track, the voice and master of
  Single Voice, This Track's Voicings, Start Voicing with Voicings, and Live Input, and an audio track's Follow Chord Track, which is Off or Single
  Voice, with its voice, This Track's Voicings and master, while the project has a chord track; the chord track's own
  **Chord Track section** has Adaptive Voicings, Automatic Scales, Acoustic Feedback, the voicing library and its
  subset, the basic voicings' Octave Offset, the piano's Custom Voicing options and range, and Shift Chords in ticks
  of 480 to a quarter note ([inspector.md](inspector.md)).

## Checks

`tests/harmony_tests.cpp`: chord names and text input with `C7sus4`, chord intervals, scales and automatic scales that
hold every note of their chords, recognizing chords, basic, piano and guitar voicings, and every Follow Chord Track mode
with Single Voice over the I-vi-IV-V progression. `tests/chordtrack_tests.cpp`: chord and scale events (adding the
track, timeline order, voicings and scales, the settings, undo, the track's removal), Chords to MIDI with the last chord
a bar long off the bar line, Follow Chord Track over reference progressions, on drum-mapped tracks, with Mute Chord
Track, Shift Chords, voicing libraries, This Track's Voicings and Single Voice with a master, audio tracks following
only in Single Voice, saved and loaded, follow settings that go with their track and come with its copy, Create Chord
Events with Detect Arpeggios and Interpret Sustain Pedal, Start Voicing, the user's own scales and changed factory
scales, a project whose rules name a scale that is gone, chord events on a chord generator's keys, Map to Chord Track and Assign Voices to Notes, each note moved
to its chord's voicing and given that voicing's voice, chord events from a synthesized audio file and after its removal,
recorded chord events, also a cycle recording's laps and from a track that only monitors (whose input stays in its
retrospective buffer, which a later recording's catch range and an insert of the buffer don't make chord events from
again), Live Input (also two keys on one note) and auditioning on the dummy device with the note probe, note-offs that
don't fit, a held chord on a removed or frozen audition track and the refusal to audition on a frozen one, Acoustic
Feedback (also on a MIDI track's channel), a chord event's own voicing with and without Adaptive Voicings, on a part
made from it and on a following track, and saving and loading, also of a hand-edited file. Audio tracks following in
Single Voice are checked in `tests/harmonyvoices_tests.cpp` (slides, a note after a pause on a chord, an event cut at
its left edge, a chord track without source chords, flattening) and with Close Gaps and merging in
`tests/hitpoints_tests.cpp` and `tests/channelformat_tests.cpp`.
`tests/chordtrack_ui_tests.cpp`: Add Track's Chord page and its refusal of a second one, drawing, typing, dragging,
double-clicking and erasing chord events on the lane, the scale lane and the keyboard that edits a scale event, the track list's chord track controls, Project >
Chord Track's items and dialogs, whose options reach the commands, on the selected parts (a selected audio part counts
as one, also for Map to Chord Track and Assign Voices to Notes with a MIDI track selected) or the selected tracks' parts
and loose audio events, pressing chord and scale events with Acoustic Feedback, the Inspector's chord settings and an
audio track's Single Voice follow, the Follow Chord Track dialog, the info line's fields for chord and scale events,
Resolve Display Conflicts, the chord editor's buttons, assistants, Detected tab, keyboard, text field and MIDI input,
several chord events selected, moved, changed, dropped on a MIDI track, a chord generator's keys and a chord pad, and
removed, MIDI parts and audio events dropped on the chord track, the Musical Scale Setup with the user's own and with
factory scales, and Start Voicing in the Inspector.
`tests/localizeddialogs_ui_tests.cpp` opens the Create Chord Events and Map to Chord Track dialogs from Project > Chord
Track for a selected MIDI part and the Follow Chord Track dialog from the Inspector in pseudo mode and audits their
titles, labels and drop-down options.

## Not yet

- Velocity areas of a chord generator's keys (p. 1336), and pads of a plug-in instrument that take chord events (p. 1337):
  the chord pads take them.
- Detect Arpeggios finds arpeggios a bar at a time: two arpeggiated chords in a bar make one or none. Chord detection
  from audio works on quarter notes of the beat grid.
