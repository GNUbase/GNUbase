# Synchronization

GNUbase sends MIDI clock and MIDI timecode (MTC) to MIDI output ports, the Destinations page of the project
synchronization setup, and follows incoming MTC, its Sources page (#197, reference manual pp. 1503-1511). The code is in
`src/engine/audio/syncoutput.cpp` and `src/engine/audio/syncinput.cpp`.

## Settings

`sync.get` returns the destinations and sources, `sync.set` changes the fields it is given and emits `sync.changed` with all of
them. Ports are keys as `channel.set` `midiPort` takes them (`backend/out/id`, [midi-output.md](midi-output.md)), up to
16 per kind, each port once in a list; they open as a track's port does and wait for a port that isn't connected. The
settings last while the engine runs.

- **MIDI Clock Destinations** (`midiClock.ports`). Where playback starts, or jumps while playing (a locate, a cycle,
  arranger mode), the ports get Stop (`FC`) if the clock ran, the Song Position Pointer (`F2`) of the next sixteenth
  note, and Continue (`FB`), or Start (`FA`) from the project start. The clock (`F8`) then ticks 24 times per quarter
  note from that sixteenth on, at the samples the project's tempo map puts them, ramps included. Where playback stops
  they get Stop. The receiver's first clock after Start or Continue is the pointer's position, as the MIDI
  specification has it, so a start between sixteenths waits for the next one. MIDI clock always follows the project
  position (MIDI Clock Follows Project Position).
- **Always Send Start Message** (`midiClock.alwaysSendStart`): Start instead of Continue, for devices that don't know
  Continue.
- **Send MIDI Clock in Stop Mode** (`midiClock.sendInStop`): while the transport stands, the clock runs on at the
  tempo at the cursor, for arpeggiators and loop generators.
- **MIDI Timecode Destinations** (`mtc.ports`): quarter frames (`F1`), four per frame, while playing, at the project
  setup's frame rate and from its start time on ([project-setup.md](project-setup.md)). MTC counts 24, 25, 30 drop and
  30 frames: 23.976 goes as 24, 24.975 as 25, 29.97 as 30 (drop-frame as 30 drop), 50, 59.94 and 60 as 25 and 30, at
  the pulled-down speed where the rate has it. After a start or a jump the first quarter frame is the first piece of
  a full timecode (8 quarter frames, 2 frames), so a receiver never mixes two positions; a time before 00:00:00:00
  waits for it. MIDI timecode always follows the project time.

## Following MIDI timecode

`sources` holds the Sources page. With **Activate External Sync** (`externalSync`) on and **MIDI Timecode** as the
timecode source (`timecode`: `mtc`; `internal` makes GNUbase the timecode master), playback follows the quarter frames
that come in at the **MIDI Input** (`mtcInput`: an input key, `backend/in/id`, or `all` for all MIDI inputs). The
timecode is a time at the project setup's start time and frame rate: MTC carries 24, 25, 30 drop or 30 frames, and the
project's frame rate says whether they are pulled down (23.976, 29.97). Following never changes the speed, which comes
from the audio clock (word clock), as the reference manual has it (p. 1506).

- **Lock Frames** (`lockFrames`, 2 to 100, default 2): after that many frames of timecode in a row, from a quarter
  frame that begins a full timecode on, playback starts where the timecode is. A timecode before the start time waits
  for it.
- While locked, a jump of the timecode, or playback that drifted more than a frame from it (a locate, a cycle), moves
  playback to where the timecode is.
- **Arranger mode** (pp. 412-413, [arranger.md](arranger.md)): while arranger mode plays a chain, playback follows
  the timecode's jumps, not its drift. The chain's own turns (a repeat, the next step) put playback somewhere else than
  the timecode, which runs on, so they are not corrected. A start, and a locate of the master to another time, move
  playback to that time (a jump is a change of more than a frame from where the timecode would be) and the chain is
  entered there, as for a locate: in the step playing if its event holds the position, else in the first step whose
  event does, at its first repeat. Outside the chain playback goes on linearly. Without arranger mode a drift of more
  than a frame is corrected as before.
- **Drop Out Frames** (`dropOutFrames`, 1 to 100, default 10): after that many frames without a quarter frame,
  playback stops.
- **Inhibit Restart ms** (`inhibitRestart`, 0 to 10000): after playback stopped, by a drop out or by the user, incoming
  timecode is ignored that long; then it has to lock again.
- **Auto-Detect Frame Rate Changes** (`detectFrameRateChanges`): a change of the incoming frame count stops playback,
  which locks again at the new one. Without it, playback goes on at the new frame count.

The audio thread decodes the quarter frames (`SyncFollower`) before the transport plays the block. They arrived a
block earlier (the MIDI input queue's latency) and the block sounds the output latency later, so playback starts at the
block's first frame where the timecode will be when that frame is heard: sample-exact for timecode that a GNUbase
master sends, as the tests check. Playback starts and stops on the audio thread (`Transport::chase`), and the command
thread takes it over as it does a stop after a punch out.

A start or a move doesn't happen where the audio tracks' disk streams aren't cued yet (#2318): while the follower has a
lock or a correction to make, it publishes where it will move playback (`SyncFollower::cueTarget`) — a target about
half a second ahead of the timecode, a whole number of blocks, kept fixed while the cue is pending. The cue thread —
or the offline render loop, before each block — cues the streams there and answers once their voices are buffered
(`acknowledgeCue`). The follower moves playback to the cued target in the block where the timecode reaches it, so that
block plays from a voice waiting there instead of silence, counted as dropouts; until then the transport goes on as it
is. If the answer comes after the timecode has passed the published target, the follower publishes a new one further
ahead, doubling the horizon at each late answer up to the cue's two-second window, and resets it once following
locks — a cue side that is always slower than the last horizon would never be answered in time. If the timecode
jumps back, away from the published target, the follower publishes at the new place. A stop needs no cue and happens
at once.

## Timing

The audio thread makes the block's messages after the graph (`SyncGenerator`) and queues them for every port of its
kind (`MidiPorts::send`), each at its frame plus the device's output latency, as the MIDI tracks' are. They come from
the transport's segments and the tempo map alone, so they are the same however playback is cut into blocks and for any
number of processing threads. While no port is set the generator rests. New settings while playing send Stop to the
ports that had the clock and start afresh: the clock ports get the song position and Continue, the MTC ports a full
timecode. A tempo change that moves the next clock away from the playback position (faster or slower tempo, a tempo
track edit, switching the tempo track) is a jump, so the receiver gets the new song position instead of a burst of
clocks or none for a while; so is a start time or frame rate change for MTC.

## Not yet

- The Sources page's other timecode sources: LTC, the ASIO positioning protocol and system link; MTC's full-frame
  message (SysEx), which positions a stopped receiver; the notification that Auto-Detect Frame Rate Changes gives.
- The Machine Control page and the MMC Master Panel: MMC and MTC's full-frame message are SysEx, which the MIDI
  ports don't send yet. With it, external sync sends the transport commands (locate, play, stop, record) to the machine
  control destination and Play waits for the incoming timecode (reference manual p. 1513); here Play still starts
  playback on the internal clock.
- MIDI Clock Follows Project Position and MIDI Timecode Follows Project Time switched off.
- The Project Synchronization Setup dialog with its Transport Start/Stop, the transport bar's Sync button and sync
  status, and keeping the settings in the user settings.

## Tests

`tests/syncinput_tests.cpp`: the follower locked to a `SyncGenerator` master at its exact position at every project
frame rate, after more Lock Frames, and with a timecode before the start time; it locks where the cue is when the cue
side answers 50 blocks after the publication, and still at the published target when the answer comes beyond the first
horizon; it publishes again where a jump back takes the timecode while a target is pending, and moves there within
about the horizon; Drop Out Frames and Inhibit Restart; a
jump of the master, a stop here and Auto-Detect Frame Rate Changes on and off; arranger mode leaving the chain's turns alone while the timecode locks and
jumps (the manual's example of arranging to external timecode, p. 412); and `sync.set` following quarter frames sent to
a dummy loopback port through the dummy device, until they drop out, again after the device opens anew, and
not from another input unless `mtcInput` is `all`. With the render loop answering each published chase, an audio track's
ramp file renders through a lock and a jump of the master frame by frame, without silence where playback runs and
without dropouts (#2318). `tests/rtcheck_tests.cpp` follows the engine's own timecode through
a loopback under the RT checker: it locks, follows the cycle's jumps and stops when the timecode drops out.
`tests/transport_tests.cpp`: a recording that waits for the punch in starts where following moves playback past it.

`tests/midioutput_tests.cpp`: the generator's clock from the project start across blocks, from within a sixteenth, with
Always Send Start Message, at a cycle's jump, with Stop, in stop mode and after a faster and a slower tempo; MTC from
one hour, from within a timecode across blocks, stopping and after a start time change; `sync.set` playing both to
dummy loopback ports through the dummy device, at the frames' times, emitting `sync.changed` and refusing a port listed
twice; and a port change while playing, which stops the old port and starts the new one with the song position.
