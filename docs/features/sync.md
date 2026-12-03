# Synchronization

GNUbase sends MIDI clock and MIDI timecode (MTC) to MIDI output ports, the Destinations page of the project
synchronization setup (#197, reference manual pp. 1503-1511). The code is in `src/engine/audio/syncoutput.cpp`.

## Settings

`sync.get` returns the destinations, `sync.set` changes the fields it is given and emits `sync.changed` with all of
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

- The Sources page: following incoming MTC (Activate External Sync, the timecode source, Lock Frames, Drop Out Frames,
  Inhibit Restart, Auto-Detect Frame Rate Changes), the ASIO positioning protocol, system link and LTC.
- The Machine Control page and the MMC Master Panel: MMC and MTC's full-frame message are SysEx, which the MIDI
  ports don't send yet.
- MIDI Clock Follows Project Position and MIDI Timecode Follows Project Time switched off.
- The Project Synchronization Setup dialog, the transport bar's Sync button and keeping the settings in the user
  settings.

## Tests

`tests/midioutput_tests.cpp`: the generator's clock from the project start across blocks, from within a sixteenth, with
Always Send Start Message, at a cycle's jump, with Stop, in stop mode and after a faster and a slower tempo; MTC from
one hour, from within a timecode across blocks, stopping and after a start time change; `sync.set` playing both to
dummy loopback ports through the dummy device, at the frames' times, emitting `sync.changed` and refusing a port listed
twice; and a port change while playing, which stops the old port and starts the new one with the song position.
