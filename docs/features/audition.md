# Auditioning and scrubbing

Listening to audio tracks without the transport (#470, reference manual pp. 252-253): the play tool's two modes
in the project window ([tools.md](tools.md)), and the commands behind them, which MCP and Lua have too. The code is
`Audition` in `src/engine/audio/audition.h`; the audio engine owns one. The crossfade editor's Play Fade Out, Play
Crossfade and Play Fade In buttons audition the crossfade's parts on its track the same way
([fades.md](fades.md), reference manual p. 392).

## Commands

- `audition.start` with `track` and `position` (samples) plays the audio track's events from there until
  `audition.stop`, as the play tool does while the mouse is pressed. With `end` (samples, after `position`) it plays
  up to there and then stops, as the sample editor's Play back Slice does ([hitpoints.md](hitpoints.md)): see
  **The end** below.
- `audition.start` with `loop` (which needs `end`) goes back from `end` to `position` without a gap, on and on until
  `audition.stop`, as the sample editor's Audition Loop does (reference manual p. 629) and the audio part editor's
  ([audio-part-editor.md](audio-part-editor.md)). It changes neither the locators nor the cycle. The loop must last at
  least 0.01 seconds, and more than a quarter of the device's block.
- `audition.start` with `tracks` (ids of audio tracks, one to 1024, instead of `track`) plays all of them together
  from `position`, each from its own events, as the audio part editor's Audition button plays the tracks of its
  selected events. The result's `track` is the first of them; `events` and `sections` don't go with it.
- `audition.scrub` with `track` and `position` plays the track from where the audio got to in its last scrub (where
  that one starts if it hasn't played yet), to `position`, forwards or backwards, in `seconds` (default: the time
  since that scrub, from 0.01 to 0.1 seconds). So speed and pitch follow how fast new positions come, as the scrub
  tool sends them while the mouse drags, and scrubs that come faster than they play, or late behind a slow command,
  carry on without gaps or jumps. The first scrub of a track only sets where the next one starts, and is the only
  one of a drag in `engine.commandLog`, which the others would fill. Each scrub also moves the project cursor to
  `position` (`transport.changed`), as the reference's scrubbing does, before it changes the audition, so that a
  busy transport fails it without a change; while the transport plays, cued exactly as `transport.locate` does, so
  that the other tracks play on without a dropout.
- `audition.stop` ends either, and closes the files it played and frees their stream buffers. If the audio thread is
  in the middle of a block with what it played, it waits for the block's end (at most 0.2 seconds) and frees that
  too, the track's player with it, rather than keep it until the next audition.
- **A media file on its own** (#730): `audition.start` and `audition.scrub` take `media` instead of `track`, as the
  sample editor's play and scrub tools play its clip (reference manual p. 630): `position` and `end` are then the
  file's sample frames, from 0 to its length, and it plays the file, also where no event plays it, without the
  events' volume, mute and fades. Scrubbing it leaves the project cursor alone; the sample editor moves the cursor
  itself, to where the frame plays in the project. Only the project's media files: not the files that warped events
  and frozen tracks play, which take those events' and channels' ids.
- **A clip** (#860): `clip` instead of `track` or `media` plays the clip's media file the same way, with the clip's
  fades at its start and end, as the sample editor's play and scrub tools and its Play back Slice play it. The
  result's `clip` is the clip and its `media` the clip's media file, so that a client tells a clip with its fades
  from its media file without them.
- **A file outside the project** (#196): `file`, a path, instead of `track`, `media` or `clip` plays an audio file that
  needn't be the project's, as the [media rack](media-rack.md)'s previewer does (reference manual p. 784);
  `position` and `end` are its sample frames. The status then has `file`, and the project stays as it is. `speed`
  (0.25 to 4) plays it tape-style with the pitch that comes with it (Tapemachine Style, p. 785), or with `keepPitch`
  stretches the time keeping the pitch (Half and Double Speed Playback, p. 785); `transpose` (-24 to 24 semitones)
  shifts its pitch without changing its length, and `linkTempo` stretches it from its own tempo (`fileTempo`, or the
  project's at the cursor without one) to the project's tempo at the cursor, keeping the pitch (Link to Project Tempo,
  p. 785); `position`, `end` and `sections` stay the file's frames then. A loop of slices (.rx2, .rex, .rcy) plays its
  slices at the loop's own tempo, where the import places them, with `position` and `end` in the frames of that
  timeline and no speed, transpose, keepPitch or tempo link.
- `audition.setLevel` with `level` changes the level of what `audition.start` plays without restarting it, as the
  media rack's Preview Level fader does while a preview plays (reference manual p. 784), ramping from the old level to
  the new one over a block.
- **An audio CD's track** (#479): `cd` instead of `track`, `media` or `clip` names a `drive` (`audioCd.drives`) and the
  number of a `track` of the disc in it, with `position` and `end` in its sample frames at 44.1 kHz. The result then has
  `cd` too. `Playback::Track::source` opens the reader that its disk stream reads instead of a media file.
- **Auditioning.** The pool panel's Audition button and Space local preview play the selected clip with
  `audition.start` (`clip`, `position` 0 and `end` at its length) and stop it with `audition.stop` ([pool.md](pool.md),
  reference manual pp. 743, 753, 1616). The offline processing window's Audition plays the selected audio's section as
  it plays now the same way, with Audition Loop (`loop`) and Audition Volume (`level`, also while it plays with
  `audition.setLevel`; [offline-processing.md](offline-processing.md), reference manual pp. 578-579).

Each returns and announces `audition.changed`: the auditioned `track`, `media` and `clip` (0 for none), the `mode`,
`off`, `play` or `scrub`, and `loop` true while it loops. Starting one ends what ran before. They need an audio device,
and an audio track, a media file or a clip of the project.

`audition.start` also accepts `level` (linear, 0 to 1, default 1) for preview gain. With a clip or media file,
`sections` optionally gives ordered, nonoverlapping `start`/`end` ranges in its source frames. Everything outside them
is muted without skipping time, as Detect Silence's Mute Gaps requires (reference manual p. 604). Omitting sections
plays normally; an empty array plays silence. Sections are validated and converted to device samples on the command
thread. The audio thread reads an immutable mask and applies gain in its existing, preallocated buffer.

With `track`, `audition.start` also accepts `events`: ids of the track's audio events (1 to 4096 of them). Only
those events then play, with their volume, fades and crossfade curves, as the crossfade editor's Play Fade Out,
Play Crossfade and Play Fade In buttons use it (reference manual p. 392): with only the outgoing event, or only
the incoming one, the other stays silent, so that each button plays its own part of the overlap rather than the
whole track. The ids are validated against the track on the command thread, and the audio thread plays the
track's playlist filtered down to them.

## The end

An audition with `end` that plays up to it ends there: the audio thread notes it with a relaxed atomic store (the
serial of the state that got there, `Audition::endedSerial`), the cue thread, which already runs beside it, sees that
and posts `audition.update` to the command thread, and offline rendering posts it after the block (it runs when the
render is done). `audition.update` is what `audition.stop` does for an audition that played to its end: it closes the
streams and announces `audition.changed` with the mode `off`. It leaves an audition that has not got there, one that
another replaced, and scrubbing alone, and such runs stay out of `engine.commandLog`. Without `end` it plays on until
`audition.stop`.

## How it plays

- Straight to the main mix's device ports, past the track's channel: its fader, pan, mute and effects don't apply, as
  the reference has it without a control room (p. 252). A mono clip plays on every channel of the main mix, the other
  clips one to one. With the control room ([control-room.md](control-room.md)) its monitors play them, or its phones
  channel when Use Phones Channel as Preview Channel (`audio.controlRoomPhonesPreview`) is on; its own audition level
  comes later.
- **Without the transport.** Auditioning never starts, stops or moves it; while the transport plays, both sound.
- A media file plays as a playlist of its own: one entry with the whole file from the project's sample 0, so that
  positions in its frames are converted to the project's sample rate, at which it plays.
- **Playing** reuses the track's playlist ([playback.md](playback.md)) with a `TrackPlayer` on a `Playback` of its
  own: the command thread cues its disk streams at the position and waits for them before the audio thread starts,
  the cue thread keeps them ahead from where the audio thread got to (or offline rendering cues them before each
  block; a new audition holds the cue thread off until its own cue is in), and the audio thread plays one block at a
  time from there, in the device's block size. The cue thread cues as for a playing transport also before the audio
  thread has played a block of the audition: it may be in the middle of the first one, and an exact cue at the start
  would move the stream it reads back there. Until then it cues as a start (`Cue::starting`): an entry at the start
  that has no voice, as when every voice of the track is busy, still gets one there and not 0.1 seconds ahead. An
  audition that starts at exactly the frame the one before reads next, or waits at, gets a voice of its own there,
  while the one before plays that voice on until the new one is out. What it plays is bit for bit what the track's
  player gives during playback.
- **Looping** splits a block at the loop's end into a segment for each pass, as the transport's cycle does, and the
  cues name the loop as a cycle, so that a voice waits at its start for each pass ahead. Each pass needs a voice of
  its own, which limits how short a loop can be (`Audition::shortestLoop`). The exact cue at the start covers the
  passes of the first 0.1 seconds, so that a short loop doesn't depend on how soon the cue thread's first cue comes.
- **Scrubbing** can't stream from disk, since it goes backwards and at any speed. The command thread reads the
  track's front layer between the two positions from its clips (each clip frame to the nearest, with the events'
  volume and fades), reads that through at the speed it takes, with linear interpolation, and hands the result to
  the audio thread, which plays it once. A scrub that comes while the last one still plays replaces it. One scrub
  reads at most 4 seconds of the track. Crossfaded layers behind the front, the reference's high quality scrub mode
  and its scrub volume are not there yet.
- Audio thread side: an `rt::SnapshotPublisher` hands it the players or the scrub's audio; it adds them to the device
  outputs after the busses, and reports where it plays through an `rt::SeqLockPair` for cueing.

## Checks

- `tests/playback_tests.cpp`: a loop repeating sample by sample with its level and sections, longer than a block and
  with several passes in one, not ended by `audition.update`, leaving the transport as it was, and its errors; a short
  loop going on through hundreds of passes while cued as the cue thread does; the shortest loop playing its first 0.1
  seconds without a gap before any cue of the cue thread.
- `tests/playback_tests.cpp`: preview gain and section edges within blocks, preserved gap timing, invalid and empty
  masks, with nonzero stereo audio in the muted gaps.
- `tests/playback_tests.cpp`: an audition with an end announcing mode `off` once when it has played to there, also in
  the middle of a block, and not before or without an end, and also with no output bus; an audition that replaced one
  before its end not ended by the first's end; several tracks played together, sample by sample, and the errors of
  `tracks`.
- `tests/audioparteditor_ui_tests.cpp`: the Audition button unchecking when its section has played, and playing the
  tracks of the events selected on two tracks.
- `tests/playback_tests.cpp`: auditioning on the dummy device plays exactly the track's samples from the position, and
  up to an end, for two block sizes, with its channel turned down and muted and another track silent, then nothing once
  stopped, and the transport unchanged; the errors without a device, for a MIDI track, a negative position and an end
  before the position; scrubbing back at normal speed and forwards at twice the speed, sample by sample, and the cursor
  following; scrubs that come before the last one played out, or two before the audio thread plays either, carrying on
  from where it got to, with and without `seconds`, and only the first in the command log; stopping closing the streams;
  a media file played from frames outside its event, past its end and at half the project's sample rate, scrubbed
  without moving the cursor, also at half the project's sample rate, and its errors, also for a hand-edited project's
  file without a sample rate or length; a clip played and scrubbed with its fades; an audition whose first block plays
  while the cue thread cues it, between reading where the audio thread plays and cueing the streams
  (`Audition::playedRead`), playing on without a gap (after waiting for the streams, so that a slow disk thread fails as
  that); an audition that starts while another plays, with the cue thread cueing between its exact cue and its state
  going out (`Audition::startCued`), starting with its own voice, which a cue for the one before would have taken for
  the next event's start.
- `tests/playback_tests.cpp`, in real time (`[realtime]`): stopping freeing what played also from the middle of an
  audio block; on the dummy device, scrubbing while the transport plays leaving the playback without dropouts, and an
  `audition.start` while another plays starting at its position without a frame left out (the cue thread held off,
  the audition before keeping its voices).
- `tests/rexfile_tests.cpp`: a REX loop previews its slices at its own tempo and refuses the speed, transpose and tempo
  link options; a file plays at half and double speed with and without kept pitch, transposed, and stretched to the
  tempo at the project cursor (with and without a file tempo), with its errors; `audition.setLevel` changing what plays
  without restarting it, ramping over a block.
- `tests/renderinplace_tests.cpp`: a frozen channel's freeze file is no media file to audition.
- `tests/poolpanel_tests.cpp`: the pool's Audition button and Space local preview with
  `transport.playbackToggleLocalPreview`, the button following `audition.changed`, and an audition failure in the
  message line.
- `tests/eventediting_tests.cpp` and `tests/uiapp_tests.cpp`: the play tool on an audio lane, on a MIDI lane, and
  scrubbing ([tools.md](tools.md)).
