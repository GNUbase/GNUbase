# Synchronization

GNUbase sends MIDI clock and MIDI timecode (MTC) to MIDI output ports, the Destinations page of the project
synchronization setup, and follows incoming MTC, its Sources page (#197, reference manual pp. 1503-1511). The code is in
`src/engine/audio/syncoutput.cpp` and `src/engine/audio/syncinput.cpp`.

## Settings

`sync.get` returns the destinations and sources, `sync.set` changes the fields it is given and emits `sync.changed` with all of
them, and also when playback locks to the timecode or loses it (`status`, below). Ports are keys as `channel.set` `midiPort` takes them (`backend/out/id`, [midi-output.md](midi-output.md)), up to
16 per kind, each port once in a list; they open as a track's port does and wait for a port that isn't connected. The
settings are the user setting `sync.setup`, so they stay after a restart, external sync switched on included.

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
  the pulled-down speed where the rate has it. After a start or a jump the ports first get MTC's full-frame SysEx
  (`F0 7F 7F 01 01` hours minutes seconds frames `F7`, the frame rate in the hours byte's bits 5-6), which positions a
  receiver that stands still, and then the quarter frames of the next full timecode (8 quarter frames, 2 frames), so a
  receiver never mixes two positions; a time before 00:00:00:00 waits for it. Where playback stops, and where the
  cursor moves while stopped, the ports get the full frame of that position, which positions a receiver that stands
  still. MIDI timecode always follows the project time.
- **Machine Control** (`machineControl`, pp. 1511-1513): with **MMC Master Active** (`active`) on and external sync on,
  the transport commands go to the machine control output (`output`, a MIDI output port key) as MIDI machine control
  SysEx (`F0 7F <deviceId> 06 ... F7`) to the machine of `deviceId` (0 to 127, 127 for all): a locate to the cursor's
  position (`44 06 01` hours minutes seconds frames subframes), play, stop, and record on (`06`, Record Strobe) or off
  (`07`, Record Exit). Play sends the locate and play, and while the timecode source is MTC it waits for the incoming
  timecode to start playback instead of starting on the internal clock (p. 1513); with the source internal, playback
  starts at once as well. A record from stop sends the locate to where recording starts, play and the record command,
  and while the timecode source is MTC it waits like a play: recording starts where the timecode locks, and the wait is
  counted in `transport.get`'s `recordWaiting` until `transport.toggle` with record cancels it, MMC master no longer
  waits (a `sync.set` that turns it or external sync off) or another project opens. `input` is the MIDI input port the
  machine is connected to, for the 2-way communication MMC needs; the machine control commands that come in there
  are followed (below). A play or record with no machine control output, or one that is gone, is refused with the
  reason — a Re-Record before its running recording is thrown away.

## Following MIDI timecode

`sources` holds the Sources page. With **Activate External Sync** (`externalSync`) on and **MIDI Timecode** as the
timecode source (`timecode`: `mtc`; `internal` makes GNUbase the timecode master), playback follows the timecode
that comes in at the **MIDI Input** (`mtcInput`: an input key, `backend/in/id`, or `all` for all MIDI inputs): the
quarter frames (`F1`), and MTC's full-frame SysEx (`F0 7F 7F 01 01` hours minutes seconds frames `F7`), which says
where the master is now, as a whole timecode at once. The timecode is a time at the project setup's start time and frame rate:
MTC carries 24, 25, 30 drop or 30 frames, and the project's frame rate says whether they are pulled down (23.976,
29.97). Following never changes the speed, which comes from the audio clock (word clock), as the reference manual has
it (p. 1506).

- **Lock Frames** (`lockFrames`, 2 to 100, default 2): after that many frames of quarter-frame timecode in a row, from a
  quarter frame that begins a full timecode on, playback starts where the timecode is. A timecode before the start time
  waits for it. A full frame doesn't count towards them: it ends the run, and while playback stands it only moves the
  cursor to where the master is — playback starts when the quarter frames that follow have locked. While playback
  is locked, a full frame is ignored: only quarter frames move it and keep it going, so a master that stops is left
  to Drop Out Frames below.
- While locked, a jump of the timecode, or playback that drifted more than a frame from it (a locate, a cycle), moves
  playback to where the timecode is.
- **Arranger mode** (pp. 412-413, [arranger.md](arranger.md)): while arranger mode plays a chain, the timecode is a
  time along the chain, not a position of the project: the chain's steps one after the other, each as long as its
  event times its repeats (`arrangerAtChainTime`). A start, a locate and a drift of more than a frame are measured
  and corrected along the chain, and playback moves to the step, the repeat and the position in its event where the
  timecode falls, so the chain's own turns agree with the timecode and are left alone. The reference's example,
  events of a minute each and the chain A-A-B-B-C-C: a master that starts at 00:00:10:00 plays the first A at 10 s,
  one that starts at 00:01:10:00 plays the second A at 10 s, not B. A step that repeats forever holds all the time
  after it, a step that pauses is timed like one that doesn't, and after the chain's end playback goes on linearly
  from the last event's end. The published target of a chase that waits for its cue is such a time too, and the cue
  walks the same step. Playback that isn't on the chain (a triggered event that loops) moves back onto it.
- **Drop Out Frames** (`dropOutFrames`, 1 to 100, default 10): after that many frames without a quarter frame,
  playback stops.
- **Inhibit Restart ms** (`inhibitRestart`, 0 to 10000): after playback stopped, by a drop out or by the user, incoming
  timecode is ignored that long; then it has to lock again.
- **Auto-Detect Frame Rate Changes** (`detectFrameRateChanges`): a change of the incoming frame count stops playback,
  which locks again at the new one, and announces the change with `sync.frameRateChanged` (`from` and `to` as
  `project.set` `frameRate` names them). Without it, playback goes on at the new frame count.

The audio thread decodes the quarter frames (`SyncFollower`) before the transport plays the block. They arrived a
block earlier (the MIDI input queue's latency) and the block sounds the output latency later, so playback starts at the
block's first frame where the timecode will be when that frame is heard: sample-exact for timecode that a GNUbase
master sends, as the tests check. Playback starts and stops on the audio thread (`Transport::chase`), and the command
thread takes it over as it does a stop after a punch out.

A start or a move doesn't happen where the audio tracks' disk streams aren't cued yet (`CuedChase`, #2318, which
[Ableton Link](link.md) uses too): while one waits, it publishes where it will take playback (`target`) — about half a
second ahead of the timecode, a whole number of blocks, kept fixed. The cue thread — or the offline render loop, before
each block — cues the streams there and answers once their voices are buffered (`acknowledge`). Playback moves in the
block where the timecode reaches the target, so that block plays from a voice waiting there instead of silence, counted
as dropouts; until then the transport goes on as it is. If the answer comes after the timecode has passed the target, a
new one is published further ahead, doubling the horizon at each late answer up to the cue's two-second window — a cue
side that is always slower than the last horizon would never be answered in time — until playback has moved. If the
timecode jumps back, away from the target, a target is published at the new place. A stop needs no cue and happens at
once.

`status` in `sync.get` says whether playback is locked to the timecode (`locked`) and the frame rate it comes in at
(`frameRate`, named as `project.set` `frameRate`, null while unlocked). The audio thread sets an atomic, and the cue
thread has the command thread announce a change (`sync.update`).

## Receiving machine control

With a **MIDI Input** named in `machineControl.input` (pp. 1511-1512), the machine control commands that come in
there as SysEx (`F0 7F <deviceId> 06 <command and data> F7`) are followed, when they are addressed to `deviceId` or to
all devices (127): the audio thread queues them (`MidiPorts::takeMachineControl`), the cue thread posts them as
`sync.machineControl`, and the command thread applies them. Stop (`01`) stops playback, play (`02`) and deferred play
(`03`) start it, and the locate (`44 06 01` hours minutes seconds frames subframes) moves the cursor to the timecode's
position at the project's frame rate, start time and sample rate, subframes as hundredths of a frame. Record Strobe
(`06`) and Record Exit (`07`) carry no data: they punch in and out as the transport's record command does — recording
starts, playback too if it stood, and a punch out leaves playback running. A command the transport refuses (a locked
recording, say) is logged and otherwise left alone. The other commands have no transport equivalent here and are
ignored.

## In the UI

- **The Project Synchronization Setup dialog** (`resources/ui/sync-setup.rml`, pp. 1507-1511): Transport > Project
  Synchronization Setup (`window.syncSetup`), the transport bar's gear, or a Ctrl- or Cmd-click on its Sync. The pages
  Sources and Destinations set what is above. Each change counts at once, and Transport Start/Stop tests the system. A
  value the engine refuses goes back to the one before, with the reason below. A chosen port that isn't connected stays
  in the lists.
- **The transport bar's External Sync section**, hidden by default as the transport panel's is, has Sync (Activate
  External Sync), the status and the gear. The status is Waiting until playback locks, then Lock and the frame rate
  (p. 1514). Transport > Activate External Sync (`sync.toggleExternal`) is the same switch.

## Timing

The audio thread makes the block's messages after the graph (`SyncGenerator`) and queues them for every port of its
kind (`MidiPorts::send`), each at its frame plus the device's output latency, as the MIDI tracks' are. They come from
the transport's segments and the tempo map alone, so they are the same however playback is cut into blocks and for any
number of processing threads. While no port is set the generator rests. New settings while playing send Stop to the
ports that had the clock and start afresh: the clock ports get the song position and Continue, the MTC ports the
full-frame SysEx. A tempo change that moves the next clock away from the playback position (faster or slower tempo, a
tempo track edit, switching the tempo track) is a jump, so the receiver gets the new song position instead of a burst of
clocks or none for a while; so is a start time or frame rate change for MTC.

## SysEx input and output

`audio::MidiMessage` carries a whole SysEx (`0xF0 ... 0xF7`, up to 32 bytes) as well as a channel or system message. The
MIDI output ports send one as the backends have it: WinMM with `midiOutLongMsg`, CoreMIDI and Windows MIDI
Services as UMP data packets of type 3 (`midi::sysex7Packets`) in the event list they send anyway, ALSA and JACK with
their SysEx paths, the dummy loopback as it is. On outputs, only the engine's own makes such messages — MTC's full
frame and MMC above. The inputs carry SysEx in as well, so that machine control and MTC's full frames can come in: WinMM
assembles the `MIM_LONGDATA` headers it is posted and JACK the events of a cycle (`midi::SysexStream`), the UMP backends
(Windows MIDI Services, CoreMIDI) assemble the data packets of type 3 (`midi::SysexInput`), ALSA takes a SysEx event
whole when it fits, and the dummy loopback passes it as it is. What the engine then does with a SysEx is above: MTC's
full frame on the timecode input positions the follower, and MMC on the machine control input is followed.

## Not yet

- The Sources page's other timecode sources: LTC and the ASIO positioning protocol (the ASIO part needs hardware to
  check), and system link beyond what [Ableton Link](link.md) does.
- The Machine Control page of the Project Synchronization Setup dialog and the MMC Master Panel (pp. 1511-1512) in the
  UI; the engine's `machineControl` settings, the MMC master's commands and receiving MMC are there.
- The Track Record Ready field (p. 1511): MMC's Write (`40`) and Masked Write (`41`) with the `4F` field, which
  record-enable the tracks a bitmap names, aren't followed; Record Strobe and Record Exit record regardless of it.
- MIDI Clock Follows Project Position and MIDI Timecode Follows Project Time switched off.

## Tests

`tests/syncinput_tests.cpp`: the follower locked to a `SyncGenerator` master at its exact position at every project
frame rate, after more Lock Frames, and with a timecode before the start time; positioned by MTC's full-frame SysEx
without locking — the cursor moves to its position while playback stands, and the quarter frames that follow lock;
while locked, full frames alone neither move playback nor keep it going, so the drop-out stops it; it locks where the
cue is when the cue side answers 50 blocks after the
publication, and still at the published target when the answer comes beyond the first horizon; it publishes again
where a jump back takes the timecode while a target is pending, and moves there within
about the horizon; Drop Out Frames and Inhibit Restart; a jump of the master, a stop here and Auto-Detect Frame Rate
Changes on and off, and the change it announces (`takeRateChange`, and through the engine `sync.frameRateChanged` with
its from and to); arranging to the timecode (the reference's example, p. 412): a start at 00:00:10:00 playing the
first step at 10 s, a locate to 00:01:10:00 playing the second A at 10 s, the chain's turn at 00:02:00:00 left alone
and a locate into the first C; and `sync.set` following quarter frames sent to a dummy loopback port through the dummy
device, until they drop out, again after the device opens anew, and not from another input unless `mtcInput` is
`all`, and following MTC's full-frame SysEx sent there the same way: the cursor moves to its position while playback
stands, and quarter frames that follow lock playback. With the render loop answering each published
chase, an audio track's ramp file renders through a lock and a jump
of the master frame by frame, without silence where playback runs and without dropouts (#2318).
`tests/rtcheck_tests.cpp` follows the engine's own timecode through
a loopback under the RT checker: it locks, follows the cycle's jumps and stops when the timecode drops out.
`tests/transport_tests.cpp`: a recording that waits for the punch in starts where following moves playback past it.

`tests/midioutput_tests.cpp`: the generator's clock from the project start across blocks, from within a sixteenth, with
Always Send Start Message, at a cycle's jump, with Stop, in stop mode and after a faster and a slower tempo; MTC's
quarter frames from a full timecode on, and its full-frame SysEx on a start, a jump and a stop, with the frame rate
code in the hours byte; `sync.set` playing both to
dummy loopback ports through the dummy device, at the frames' times, emitting `sync.changed` and refusing a port listed
twice; the setup after a restart, and without values that don't fit;
and a port change while playing, which stops the old port and starts the new one with the song position. MMC master:
`sync.set`'s `machineControl` and what it refuses, and the locate, play, stop and record SysEx that the transport
commands send to the machine control output, with Play waiting for the timecode the machine then sends and locking to
it, and nothing sent without MMC master active. Also: the locate command's `44 06 01` form with the subframes; play
sent and playback started at once with the timecode source internal; a record from stop that starts recording where
the timecode locks, and a Re-Record that records again where it locks; the record's locate at the left locator with
`recordStart` `leftLocator`; a locate while stopped sending the full frame; play refused with the reason when
the machine control output is missing or gone; the waiting record counted in `transport.get`'s `recordWaiting`,
cancelled by `transport.toggle` with record, and off when MMC master no longer waits or another project opens; a
Re-Record refused with the output gone that keeps the running recording; and a record with the source internal and
no output refused as a play is. `tests/midi2_tests.cpp` checks `midi::sysex7Packets`, the UMP type-3 packets a SysEx
becomes, carrying only the bytes between the `F0` and the `F7`, and `midi::SysexInput`, which assembles the type-3
data packets an input receives back into whole messages, complete or in start-continue-end chunks. `tests/sysex_tests.cpp`
checks `midi::SysexStream`, the raw-byte assembly WinMM's and JACK's inputs use: whole in one chunk, split over
chunks with only the `F7` ending a message, one that doesn't fit a message dropped with the rest of it up to its `F7`,
a chunk that begins in the middle of one dropped the same way, an `F0` always starting a new message after an unfinished
one — short or too long — and an abort when another status byte ends it.

`tests/machinecontrol_tests.cpp`: receiving MMC at the machine control input (`sync.set` `machineControl` `input`),
sent to a dummy loopback through the dummy device: play, deferred play, play to all devices and stop move the
transport, the locate moves the cursor to the timecode's position at the project's frame rate, start time and sample
rate; a command for another device id, one from another input, and a locate that isn't the target-point form are
ignored; Record Strobe and Record Exit start and end recording as `transport.record` does; and without a machine
control input nothing comes in.

`tests/syncsetup_ui_tests.cpp`: the dialog's sources and destinations, a refused number, Transport Start/Stop and what it
shows when it opens again; the transport bar's Sync and its status while timecode comes in and drops out, Ctrl-click and
the Transport menu's switch.
