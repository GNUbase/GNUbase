# MIDI files

Standard MIDI files (SMF) are exported and imported in `src/engine/midifile` (#137), on the command thread like every file:

- `smf.h` is the file format: tracks of MIDI 1.0 channel messages, SysEx and meta events at ticks, and `write` and `read` for files of type 0, 1 and 2. The writer uses running status and ends every track with an end-of-track event. The reader also takes running status across meta events, unknown chunks, a missing end-of-track event, a cut-off last chunk, SysEx sent in packets and files in a RIFF (RMID) container; SMPTE time division is refused. A track ends before tick 2^32, so that every position fits in 64 bits as project ticks.
- `midiconvert.h` converts between the file and the project. **Export** (`midiFile.export`): type 0 puts everything in
  one track, type 1 a tempo track (the project's name, tempo, time signatures and the active marker track's markers),
  then a track per MIDI or instrument track, named after it, and a track per other marker track with markers, with its
  name and markers only (#171, [markers.md](markers.md)). Notes and controllers are written as they play, cut at the end
  of their parts, at a chosen resolution (24-960 ticks per quarter note); a file can't hold the notes' play probability
  and velocity variance, so it gets the notes playback plays, with the velocities it varies them to, as Merge MIDI in
  Loop does ([midi-functions.md](midi-functions.md), reference manual pp. 1171, 1173). Values go from MIDI 2.0
  resolution to MIDI 1.0 by the MIDI 2.0 rules (`midivalues.h`); a note-on's velocity is at least 1, the note-off
  carries the release velocity, and a program change with a bank is preceded by bank select (controllers 0 and 32).
  Registered and assignable controllers are written as parameter number and data entry control changes, as they play
  ([controller-lanes.md](controller-lanes.md), #177). Text, lyrics and SMF events ([list-editor.md](list-editor.md),
  #719) are written as their meta events, with the events of their tick, so that a type 0 file has them too. A note's
  syllable ([lyrics.md](lyrics.md), #1860) is written as a lyrics event at the note's start. Tempo ramps become a jump
  per sixteenth note, each taking as long as the ramp does there. At one tick, meta events come first, then note-offs,
  controllers and note-ons, as the sequencer plays them. A note ends where the next note of its pitch and channel
  starts: a note-off ends the oldest sounding note of its key, so overlapping notes of one key would otherwise be read
  back paired differently. A range exports what starts in it, moved to the file's start, with the tempo and signature in
  effect at its start. The export options (reference manual pp. 207-208, #2765) add each track's Inspector program and
  bank as bank select and program change events and its MIDI volume and pan as CC 7 and CC 10 events at the file's start
  (`inspectorPatch`, `inspectorVolumePan`), the tracks' reading MIDI automation lanes as their controller events
  (`automation`), and what the tracks' MIDI modifiers and inserts (`inserts`) and sends (`sends`) make of their events,
  as playback plays them. Export includes Delay (`delay`, #3101) writes the notes and controllers where the track's
  delay plays them ([playback.md](playback.md)), the same time later or earlier at any tempo, before the MIDI inserts
  and sends play them; a range then has what plays in it. Nothing goes before the project's start: notes are written at
  it with their length, and of the controllers the last of each kind. Automation, the patch and the volume and pan stay
  where they are. Without `delay` the file has the events where they are in the project. File > Export > MIDI File shows
  these options over the user settings `midi.export*` ([file-import.md](file-import.md)).
- **Import** (`midiFile.import`) gives a MIDI or instrument track per file track with events, or per MIDI channel for
  type 0, with one part from the bar of its first event to the end of the bar of its last. The first note-on of a pitch
  and channel is the first one a note-off ends; notes without one end with their track. Bank select at the tick of a
  program change becomes its bank. Parameter number and data entry control changes become registered and assignable
  controllers ([controller-lanes.md](controller-lanes.md), #737). Text and lyrics meta events become text and lyrics
  events of the track's part, their text read as names are, except that a lyrics event at the start of a note that has
  no syllable yet becomes the note's syllable ([lyrics.md](lyrics.md), #1860); every other meta event with a type below
  128, except the track name, the end of track, the tempo, the time signature and the marker, becomes an SMF event of
  the track's part, its type as `number` and its bytes as `data`; a type 1 file's first track, the conductor track,
  makes no track of nothing but such events and text. A type 0 file read by channel gives its text to channel 1's track,
  or to the next channel's where channel 1 has nothing else. The file's tempo and time signatures replace the project's
  unless `tempo` is false: tempo is kept to 1-999 BPM, signatures move to the next bar start and those with a beat the
  project can't hold are left out. Markers are added unless `markers` is false: to the active marker track, except that
  a type 1 file's tracks of nothing but a name and markers become marker tracks of their own while the project has room
  for them. The tracks of a type 2 file are independent sequences: they are laid out one after another, each from the
  first bar start after the previous one's end and at 120 BPM in 4/4 unless it sets its own. Track and marker names stay
  as they are if they are valid UTF-8 and are otherwise read as Windows-1252, the superset of Latin-1 most such files
  use. The import options (position, dissolving type 0 files, one part, the first patch and volume and pan as track
  settings, controllers as automation, #478) are in [file-import.md](file-import.md). The import is one undo step, made
  of the same `track.add`, `midiPart.add`, `note.add`, `controller.add`, `channel.set` and `midi.extractAutomation` a
  client would send, so it emits their events.
- MIDI 1.0 data survives a round trip unchanged: export and import give back the notes, controllers, tempo, time signatures and markers, and importing a file GNUbase wrote and exporting it again gives the same bytes, except for SMF events the import does not read back: the tempo, the time signature, the marker and the end of track, which become tempo, signatures, markers and track ends instead, and any event of a type 128 or above, which the import leaves out.
- Controller ramps ([controller-lanes.md](controller-lanes.md), #737): a controller event that ramps is written with a
  point every sixteenth note where its MIDI 1.0 value changes, as playback interpolates it, and import gives its events
  steps. A poly pressure ramp is written only while a note of its pitch plays, so nothing goes out in a gap between such
  notes (#2550).
- A muted part, note or controller event doesn't play (reference manual p. 276), so export leaves it out, in type 0 and
  type 1 files and in a part exported as a MIDI file (p. 277).
