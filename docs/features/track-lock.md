# Track lock

Reference manual: pp. 171–180, 192, 276.

Lock protects a track's events and parts from accidental editing (#2929). `track.set` `lock` switches it on audio,
instrument, MIDI, group and effect tracks; `Track::lock` is saved with the project and each change is an undo step.
Group and effect tracks have no events, so their Lock only shows. The tempo and signature tracks use the same field for
their events ([tempo-track.md](tempo-track.md), [signature-track.md](signature-track.md)); the transpose track has its
own ([transpose.md](transpose.md)).

## What it protects

While a track is locked, no command adds, changes, moves or removes its events, parts, notes, controller events,
patterns or track versions, whichever command it is:

- **Commands that leave locked events alone** (`event.set` `lock`, [parts-and-events.md](parts-and-events.md)), such as
  range edits, `event.split` without `events`, Quantize or the project rules, treat every event of a locked track as
  locked: `isLocked` in `document.h` asks for the event's or part's own lock and its track's. Edits of several tracks so
  change the others and leave the locked one as it is, and commands that name a locked event are refused.
- **`range.set`, `range.volumeCurve`, `range.fades` and `track.cleanUpLanes`**, which do change locked events, leave
  those of a locked track alone too (`trackLocked`). They are refused when only locked tracks have something to change.
- **Every other command** is refused with "*track* is locked" and changes nothing. `ProjectModel` compares the locked
  tracks' contents before and after each edit (`requireLockedKept` in `projectmodel.cpp`), also after every command of a
  transaction, for which only the locked tracks' contents are copied, so a command written later is covered too. That
  includes moving or pasting onto the track, removing the track with its events, switching its version, muting its
  events, grouping them, sending them to the back, and editing a shared copy on another track.

What only follows something else still changes: positions and lengths with the tempo, the sample rate, the track's time
base or a media file relinked at another sample rate. The track's settings, channel (its delay too, which moves only
when the events play) and automation stay editable, its automation points with cut, paste and copies too
([automation-tracks.md](automation-tracks.md)), its events can be copied elsewhere, and undo and redo don't ask for the
lock, as locking is a step of its own.

## Recording

`transport.record` (and `transport.toggle`'s `record`) is refused while a record-enabled track is locked, also one that
is record-enabled because it is selected ([midi-recording.md](midi-recording.md)), so that no performance is lost; a
Re-Record refused this way leaves the running recording as it is. The track's record enable and monitoring still let it
be played. An automatic punch in records on the other tracks only. A track locked while it records gets no events: the others' recordings are added, and
`recording.failed` says that this one's isn't, with the audio file, which stays in the record folder.
`midi.insertRetrospective` is refused and keeps its buffer.

`track.renderInPlace` refuses to mute the events of a locked track or to remove it before it renders.

## UI

- **Track list**: the Lock control (`lock`, a button with a padlock, `.checked` while on), which the track controls
  settings dialog offers for the five track types; it isn't among the defaults ([track-list.md](track-list.md)).
- **Inspector**: a Lock button in Basics ([inspector.md](inspector.md)).
- The events of a locked track show the lock icon in the event display (p. 276), and the audio part editor treats them
  as locked. The MIDI editors' Visibility tab can't show a locked track (p. 1151).

## Tests

`tests/tracklock_tests.cpp` runs the editing commands against a track, unlocked and locked, edits of several tracks,
shared copies, tempo, time base and sample rate changes, transactions, and saving; `tests/recording_tests.cpp`,
`tests/midirecording_tests.cpp` and `tests/renderinplace_tests.cpp` recording and render in place;
`tests/tracklist_tests.cpp` and `tests/inspector_tests.cpp` the two buttons.
