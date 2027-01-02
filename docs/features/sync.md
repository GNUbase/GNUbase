# Synchronization

GNUbase sends MIDI clock and MIDI timecode (MTC) to MIDI output ports, the Destinations page of the project
synchronization setup, follows incoming MTC and linear timecode (LTC), its Sources page, and speaks MIDI machine control
(MMC) in both directions, its Machine Control page and the MMC Master Panel (#197, reference manual pp. 1503-1514). The
code is in `src/engine/audio/syncoutput.cpp`, `syncinput.cpp` and `ltcreader.cpp`.

## Settings

`sync.get` returns the destinations and sources, `sync.set` changes the fields it is given and emits `sync.changed` with
all of them, and also when playback locks to the timecode or loses it (`status`, below). Ports are keys as `channel.set`
`midiPort` takes them (`backend/out/id`, [midi-output.md](midi-output.md)), up to 16 per kind, each port once in a list;
they open as a track's port does and wait for a port that isn't connected. The settings are the user setting
`sync.setup`, so they stay after a restart, external sync switched on included.

- **MIDI Clock Destinations** (`midiClock.ports`). Where playback starts, or jumps while playing (a locate, a cycle,
  arranger mode), the ports get Stop (`FC`) if the clock ran, the Song Position Pointer (`F2`) of the next sixteenth
  note, and Continue (`FB`), or Start (`FA`) from the project start. The clock (`F8`) then ticks 24 times per quarter
  note from that sixteenth on, at the samples the project's tempo map puts them, ramps included. Where playback stops
  they get Stop. The receiver's first clock after Start or Continue is the pointer's position, as the MIDI specification
  has it, so a start between sixteenths waits for the next one.
- **MIDI Clock Follows Project Position** (`midiClock.followsProjectPosition`, default true): with it on, MIDI clock
  follows the project position as above; with it off, the ports get no Song Position Pointer, the first start is Start
  and later starts Continue (or Start with Always Send Start Message), and a locate or cycle while playing sends
  nothing: the clock goes on with the first clock at or after the new position, with no pause.
- **Always Send Start Message** (`midiClock.alwaysSendStart`): Start instead of Continue, for devices that don't know
  Continue.
- **Send MIDI Clock in Stop Mode** (`midiClock.sendInStop`): while the transport stands, the clock runs on at the tempo
  at the cursor, for arpeggiators and loop generators.
- **MIDI Timecode Destinations** (`mtc.ports`): quarter frames (`F1`), four per frame, while playing, at the project
  setup's frame rate and from its start time on ([project-setup.md](project-setup.md)). MTC counts 24, 25, 30 drop and
  30 frames: 23.976 goes as 24, 24.975 as 25, 29.97 as 30 (drop-frame as 30 drop), 50, 59.94 and 60 as 25 and 30, at the
  pulled-down speed where the rate has it. After a start or a jump the ports first get MTC's full-frame SysEx (`F0 7F 7F
  01 01` hours minutes seconds frames `F7`, the frame rate in the hours byte's bits 5-6), which positions a receiver
  that stands still, and then the quarter frames of the next full timecode (8 quarter frames, 2 frames), so a receiver
  never mixes two positions; a time before 00:00:00:00 waits for it. Where playback stops, and where the cursor moves
  while stopped, the ports get the full frame of that position, which positions a receiver that stands still.
- **MIDI Timecode Follows Project Time** (`mtc.followsProjectTime`, default true): with it on, MTC follows the project's
  starts, jumps and locates as above; with it off, a start still carries the project's time and position with its full
  frame, and a stop with its full frame, but a locate or cycle while playing moves neither: the quarter frames go on
  evenly from where they were, with no full frame.
- **Machine Control Output Settings** (`machineControl`, pp. 1512-1513): with **MMC Master Active** (`active`) on and
  external sync on, the transport commands go to the machine control output (`output`, a MIDI output port key) as MIDI
  machine control SysEx (`F0 7F <deviceId> 06 ... F7`) to the machine of `deviceId` (0 to 127, 127 for all): a locate to
  the cursor's position (`44 06 01` hours minutes seconds frames subframes), play, stop, and record on (`06`, Record
  Strobe) or off (`07`, Record Exit). Play sends the locate and play, and while the timecode source is MTC or LTC it
  waits for the incoming timecode to start playback instead of starting on the internal clock (p. 1513); with the source
  internal, playback starts at once as well. A record from stop sends the locate to where recording starts, play and the
  record command, and while the timecode source is MTC or LTC it waits like a play: recording starts where the timecode
  locks, and the wait is counted in `transport.get`'s `recordWaiting` until `transport.toggle` with record cancels it,
  MMC master no longer waits (a `sync.set` that turns it or external sync off) or another project opens. `input` is the
  MIDI input port the machine's responses come in at, and `tracks` the number of its audio tracks (1 to 64), both for
  the [MMC Master Panel](#the-mmc-master-panel). A play or record with no machine control output, or one that is gone,
  is refused with the reason — a Re-Record before its running recording is thrown away.
- **Machine Control Input Settings** (`machineControlInput`, p. 1511): with **MMC Slave Active** (`active`) on, the
  machine control commands that come in at `input`, a MIDI input port key, for `deviceId` or for all devices (127) are
  followed ([below](#receiving-machine-control)), and what the master reads goes back to it at `output`, a MIDI output
  port key.
- **In a render through external hardware** (#3334, p. 51): an export, a render in place or a freeze that plays through
  the external effects and instruments ([external-hardware.md](external-hardware.md)) clocks and timecodes the
  destinations from its own playback, at its own tempo and positions, and the live engine sends nothing to them
  meanwhile: the project playing elsewhere doesn't reach the hardware. All of the destinations count, not only the
  ports of the hardware that the render plays through. A clock that the project played until the render took over gets
  Stop first, so that a receiver stands while the render positions it. Settings that came since the live engine's last
  block reach it at the render's first block instead, as no block of the live engine takes them over while the render
  plays; ones that come while it plays wait until it ended, and its Stop goes to the ports that the render drove, not to
  the ones the settings name by then. Once the render ended, was cancelled or its device stopped, the clock destinations
  get Stop again, and the live engine starts afresh: the Song Position Pointer of where it plays, Continue, and its
  clocks from there on, or the full frame of MTC.

## Following MIDI timecode

`sources` holds the Sources page. With **Activate External Sync** (`externalSync`) on and **MIDI Timecode** as the
timecode source (`timecode`: `mtc`; `internal` makes GNUbase the timecode master), playback follows the timecode that
comes in at the **MIDI Input** (`mtcInput`: an input key, `backend/in/id`, or `all` for all MIDI inputs): the quarter
frames (`F1`), and MTC's full-frame SysEx (`F0 7F 7F 01 01` hours minutes seconds frames `F7`), which says where the
master is now, as a whole timecode at once. The timecode is a time at the project setup's start time and frame rate: MTC
carries 24, 25, 30 drop or 30 frames, and the project's frame rate says whether they are pulled down (23.976, 29.97).
Following never changes the speed, which comes from the audio clock (word clock), as the reference manual has it (p.
1506).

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
  playback stops. Timecode that ends before playback has started is forgotten after as many, so it doesn't start it any
  more.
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
block that starts nearest to where the timecode reaches the target, since the timecode's position varies by a sample
from frame to frame and a tape can run a little fast or slow, so that block plays from a voice waiting there instead of
silence, counted as dropouts; until then the transport goes on as it is. If the answer comes after the timecode has
passed the target, a new one is published further ahead, doubling the horizon at each late answer up to the cue's
two-second window — a cue side that is always slower than the last horizon would never be answered in time — until
playback has moved. If the timecode jumps back, away from the target, a target is published at the new place. A stop
needs no cue and happens at once.

`status` in `sync.get` says whether playback is locked to the timecode (`locked`) and the frame rate it comes in at
(`frameRate`, named as `project.set` `frameRate`, null while unlocked). The audio thread sets an atomic, and the cue
thread has the command thread announce a change (`sync.update`).

## Following linear timecode

With `timecode` `ltc`, playback follows the linear timecode (SMPTE 12M) that comes in as audio at the **Audio Input**
(`ltcInput`, the name of an input port in `audio.ports`, or empty for the first one). The reference reads LTC only
through an audio device with an LTC reader of its own (the ASIO positioning protocol, p. 1508); reading it from the
audio works with every device. The Timecode Source Preferences, the status, the cue before a start and a jump, and
arranger mode are those of MIDI timecode above.

`LtcReader` decodes the biphase mark code sample by sample on the audio thread, forwards at 24 to 30 frames per second
with room for a tape that runs fast or slow. A transition counts from the sample where the signal crossed zero, once it
is a quarter of its peak level into the other half of the wave, so levels down to -60 dBFS, either polarity, rounded
edges and noise are fine. A frame counts when its 80 bits stand between two sync words and its digits are a timecode, so
the first frame after silence or a drop-out only finds the next one. LTC says whether it drops frames, but not how many
frames it counts: that comes from how long a frame took, so a 25 fps tape that runs more than 2 % slow is taken for 24
fps.

The frame's end is where the tape was when that sample came in, and the samples of a block came in the device's input
latency before it plays, and are heard its output latency after. So playback starts at the timecode's position at the
end of the last frame plus the samples since then plus both latencies, to the sample (`SyncFollower::followLtc`), or as
far off it as a tape that runs fast or slow drifts while the start waits for its cue. The reader counts at the device's
sample rate, which can be another than the project's. `recordShift` isn't part of it.

## Receiving machine control

With **MMC Slave Active** on (`machineControlInput`, p. 1511), the machine control commands that come in at its MIDI
input as SysEx (`F0 7F <deviceId> 06 <command and data> F7`, several commands in one message too) are followed, when
they are addressed to `deviceId` or to all devices (127): the audio thread queues them
(`MidiPorts::takeMachineControl`), the cue thread posts them as `sync.machineControl`, and the command thread applies
them. Stop (`01`) stops playback, play (`02`) and deferred play (`03`) start it, and the locate (`44 06 01` hours
minutes seconds frames subframes) moves the cursor to the timecode's position at the project's frame rate, start time
and sample rate, subframes as hundredths of a frame. Record Strobe (`06`) and Record Exit (`07`) carry no data: they
punch in and out as the transport's record command does — recording starts, playback too if it stood, and a punch out
leaves playback running. Write (`40`) and Masked Write (`41`) of the Track Record Ready field (`4F`) set the record
enable of the audio tracks: the master's track 1 is the project's first audio track, and so on in the track list's
order; tracks whose bytes a Write leaves out are off, and a Masked Write changes only the bits of its mask. Each track
is set alone, also in a link group that links record enable. Read (`42`) is answered with the fields asked for, in one
response in the order asked: the Selected Time Code (`01`) as `F0 7F <deviceId> 07 01` hours minutes seconds frames
subframes `F7`; the Motion Control Tally (`48`, three bytes: state Stop `01` or Play `02`, process none `7F` and both
successes achieved `11`); and the Record Status (`4D`, one byte: activity `01` while recording, `00` otherwise; only
`01` is recording, `04` rehearsing and `06` record pause are not). A command the transport refuses (a locked recording,
say) is logged and otherwise left alone. The other commands have no transport equivalent here and are ignored.

## The MMC Master Panel

The panel (p. 1512) controls an external machine by itself, at the ports of `machineControl`, whether MMC Master Active
and external sync are on or not. The engine keeps what it shows: `sync.machine` returns it, `sync.setMachine` changes
it, and `sync.machineChanged` announces every change.

- **1, 2, 3, 4** ... and **A1, A2, TC, VD** (`armed`): the machine's tracks armed for recording, as many audio tracks as
  `machineControl.tracks` says, the two auxiliary tracks, timecode and video. A change sends MMC's Write of the Track
  Record Ready field with the bitmap of all of them, and so does a smaller `machineControl.tracks` that leaves an armed
  one out.
- **Online** (`online`): the transport buttons work, which send Rewind (`05`), Fast Forward (`04`), Stop (`01`), Play
  (`02`) and Record Strobe (`06`) with `sync.machineCommand`. While it is online and the audio device runs, the cue
  thread has the machine asked five times a second for its timecode, motion state and record status (Read of `01`, `48`
  and `4D`, `sync.pollMachine`), and its answers at `machineControl.input` are the panel's time display (`timecode`),
  motion state (`motion`: stop, play, fastForward, rewind, pause, eject, variablePlay, search, shuttle or step) and
  record status (`recording`: true or false once the machine has sent its Record Status, null until then). Offline
  there, or after a second without an answer, it shows Offline (`connected` false) with no motion state or record
  status. An output that disappears switches it offline.

Online and the armed tracks last until GNUbase quits or the output or the device ID changes, which is another machine.

## In the UI

- **The Project Synchronization Setup dialog** (`resources/ui/sync-setup.rml`, pp. 1507-1512): Transport > Project
  Synchronization Setup (`window.syncSetup`), the transport bar's gear, or a Ctrl- or Cmd-click on its Sync. The pages
  Sources, Destinations and Machine Control set what is above; the output's MMC Device ID 127 shows as All. Each change
  counts at once, and Transport Start/Stop tests the system. A value the engine refuses goes back to the one before,
  with the reason below. A chosen port that isn't connected stays in the lists. The rows of external effects and
  instruments in the Audio Connections add and remove their hardware's port as a clock or timecode destination too
  ([external-hardware.md](external-hardware.md)).
- **The transport bar's External Sync section**, hidden by default as the transport panel's is, has Sync (Activate
  External Sync), the status and the gear. The status is Waiting until playback locks, then Lock and the frame rate (p.
  1514). Transport > Activate External Sync (`sync.toggleExternal`) is the same switch.
- **The MMC Master Panel** (`resources/ui/mmc-master.rml`): Studio > More Options > MMC Master Panel
  (`window.mmcMaster`) opens or closes it, in a window of its own that workspaces keep; it shows the machine's timecode,
  motion state and record status. What the engine refuses, such as an output that isn't connected, shows at the bottom.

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

`audio::MidiMessage` carries a whole SysEx (`0xF0 ... 0xF7`, up to 32 bytes) as well as a channel or system message. An
input hands on a longer one in pieces, a message each, numbered with `piece` ([midi-recording.md](midi-recording.md)). The
MIDI output ports send one as the backends have it: WinMM with `midiOutLongMsg`, CoreMIDI and Windows MIDI
Services as UMP data packets of type 3 (`midi::sysex7Packets`) in the event list they send anyway, ALSA and JACK with
their SysEx paths, the dummy loopback as it is. On outputs, only the engine's own makes such messages — MTC's full
frame and MMC above. The inputs carry SysEx in as well, so that machine control and MTC's full frames can come in: WinMM
reads the `MIM_LONGDATA` headers it is posted, JACK the events of a cycle and ALSA its SysEx events as one stream of bytes
(`midi::SysexStream`), the UMP backends (Windows MIDI Services, CoreMIDI) the data packets of type 3
(`midi::SysexInput`), and the dummy loopback passes what it gets as it is. What the engine then does with a SysEx is above: MTC's
full frame on the timecode input positions the follower, and MMC on the machine control input is followed.

## Not yet

- The Sources page's other timecode sources: the ASIO positioning protocol (which needs hardware to check), and system
  link beyond what [Ableton Link](link.md) does.

## Tests

`tests/syncinput_tests.cpp`: the follower locked to a `SyncGenerator` master at its exact position at every project
frame rate, after more Lock Frames, and with a timecode before the start time; positioned by MTC's full-frame SysEx
without locking — the cursor moves to its position while playback stands, and the quarter frames that follow lock; while
locked, full frames alone neither move playback nor keep it going, so the drop-out stops it; timecode that ends before
the start time doesn't start playback; it locks where the cue is when the cue side answers 50 blocks after the
publication, and still at the published target when the answer comes beyond the first horizon; it publishes again where
a jump back takes the timecode while a target is pending, and moves there within about the horizon; Drop Out Frames and
Inhibit Restart; a jump of the master, a stop here and Auto-Detect Frame Rate Changes on and off, and the change it
announces (`takeRateChange`, and through the engine `sync.frameRateChanged` with its from and to); arranging to the
timecode (the reference's example, p. 412): a start at 00:00:10:00 playing the first step at 10 s, a locate to
00:01:10:00 playing the second A at 10 s, the chain's turn at 00:02:00:00 left alone and a locate into the first C; and
`sync.set` following quarter frames sent to a dummy loopback port through the dummy device, until they drop out, again
after the device opens anew, and not from another input unless `mtcInput` is `all`, and following MTC's full-frame SysEx
sent there the same way: the cursor moves to its position while playback stands, and quarter frames that follow lock
playback. With the render loop answering each published chase, an audio track's ramp file renders through a lock and a
jump of the master frame by frame, without silence where playback runs and without dropouts (#2318).
`tests/rtcheck_tests.cpp` follows the engine's own timecode through a loopback under the RT checker: it locks, follows
the cycle's jumps and stops when the timecode drops out. `tests/transport_tests.cpp`: a recording that waits for the
punch in starts where following moves playback past it.

`tests/midioutput_tests.cpp`: the generator's clock from the project start across blocks, from within a sixteenth, with
Always Send Start Message, at a cycle's jump, with Stop, in stop mode, after a faster and a slower tempo, and with MIDI
Clock Follows Project Position off (no song position pointer, Start at the receiver's start, Continue after a stop, and
nothing sent on a locate while playing, which goes on with the next clock, also between sixteenths); MTC's quarter
frames from a full timecode on, its full-frame SysEx on a start, a jump and a stop, with the frame rate code in the
hours byte, and with MIDI Timecode Follows Project Time off (a start at the project's time, locates and cycle jumps
ignored with the quarter frames going on evenly, and the next start after a stop at the project's time again);
`sync.set` playing both to dummy loopback ports through the dummy device, at the frames' times, emitting `sync.changed`
and refusing a port listed twice; the setup after a restart, and without values that don't fit; and a port change while
playing, which stops the old port and starts the new one with the song position. MMC master: `sync.set`'s
`machineControl` and what it refuses, and the locate, play, stop and record SysEx that the transport commands send to
the machine control output, with Play waiting for the timecode the machine then sends and locking to it, and nothing
sent without MMC master active. Also: the locate command's `44 06 01` form with the subframes; play sent and playback
started at once with the timecode source internal; a record from stop that starts recording where the timecode locks,
and a Re-Record that records again where it locks; the record's locate at the left locator with `recordStart`
`leftLocator`; a locate while stopped sending the full frame; play refused with the reason when the machine control
output is missing or gone; the waiting record counted in `transport.get`'s `recordWaiting`, cancelled by
`transport.toggle` with record, and off when MMC master no longer waits or another project opens; a Re-Record refused
with the output gone that keeps the running recording; and a record with the source internal and no output refused as a
play is. `tests/midi2_tests.cpp` checks `midi::sysex7Packets`, the UMP type-3 packets a SysEx becomes, carrying only the
bytes between the `F0` and the `F7`, and `midi::SysexInput`, which assembles the type-3 data packets an input receives
back into whole messages, complete or in start-continue-end chunks. `tests/sysex_tests.cpp` checks `midi::SysexStream`,
the stream of bytes WinMM's, JACK's and ALSA's inputs use: whole in one chunk, split over chunks with only the `F7`
ending a message, a longer one in pieces, which `midi::SysexAssembler` puts together per port, a chunk that begins in
the middle of one dropped up to its `F7`, an `F0` always starting a new message after an unfinished one, and an abort
when another status byte ends it.

`tests/ltc_tests.cpp` makes LTC as audio: `LtcReader` at every frame rate and at 44.1 to 192 kHz, with the sample each
frame ends at, from a tape that is noisy, rounded, quiet, upside down and off speed, nothing from noise and silence, and
again after a cut; the follower locked where the tape is heard, both latencies included, at 25 and 29.97 fps and from a
slow tape, and stopped when it ends; a tape that ends before the start time or during the cue, which starts nothing; LTC
read with the device at another sample rate than the project; and `sync.set` with `timecode` `ltc` following a file that
is auditioned into the dummy device's loopback at the second input, to the sample.

`tests/machinecontrol_tests.cpp`: receiving MMC at the machine control input (`sync.set` `machineControlInput`), sent to
a dummy loopback through the dummy device: play, deferred play, play to all devices and stop move the transport, the
locate moves the cursor to the timecode's position at the project's frame rate, start time and sample rate; a command
for another device id, one from another input, and a locate that isn't the target-point form are ignored; Record Strobe
and Record Exit start and end recording as `transport.record` does; Write and Masked Write arm the audio tracks, linked
ones each alone, cut short messages and other fields do nothing, Read gets the position, and Read of the Motion Control
Tally and Record Status answers with the transport's motion state and whether it records; and without a machine control
input, with MMC Slave Active off or at the port of the machine's responses nothing comes in. Also the MMC Master Panel's
machine: the bytes of its armed tracks and commands, what is refused offline and without an output, its timecode alone
leaving motion state and record status unknown, then all of them from its answers with rehearsing and record pause not
recording, gone after a second without one or with its output, fewer tracks, and another device ID starting afresh.

`tests/externalinstruments_tests.cpp` has a render's destinations: the clock and MTC of an export through external
hardware, its clocks across a tempo change (with the project playing its tempo track), the destinations that the
settings gave before the render's first block, the Stop on the ports that it drove rather than the ones that the
settings named while it played, the project playing elsewhere meanwhile and the live engine's clock off the port, and
the Stop of a cancelled export and of one whose device stops.

`tests/syncsetup_ui_tests.cpp`: the dialog's sources and destinations, the follows options, a refused number, Transport
Start/Stop and what it shows when it opens again; the transport bar's Sync and its status while timecode comes in and
drops out, Ctrl-click and the Transport menu's switch. Also the audio input for LTC and the Machine Control page, and
the MMC Master Panel against a machine on dummy loopback ports, with its motion state and record status, Unknown until
the machine sends them.
