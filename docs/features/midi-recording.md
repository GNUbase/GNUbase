# MIDI recording

Recording MIDI onto record-enabled MIDI and instrument tracks (#97, reference manual pp. 347-355 and the MIDI and
Record - MIDI preferences, pp. 1609-1616). It shares record enable, the transport's record state, takes and
`recording.add` with audio recording ([recording.md](recording.md)), so a recording of audio and MIDI tracks is one
undo step.

- **Record enable, monitor and MIDI input.** MIDI and instrument tracks have the record enable and monitor buttons
  (`channel.set` with `recordEnable` and `monitor`, in the track list and the inspector) and a MIDI input, `midiInput`:
  `all` (all MIDI inputs, the default: every input port whose `inAllInputs` is on, see `midi.setPort`, and the
  on-screen keyboard, [onscreen-keyboard.md](onscreen-keyboard.md)), `none`, or a single input port by its
  `midi.portSettings` key such as `dummy/in/Keys` (p. 348, #641), also one outside all MIDI inputs or not connected
  now; the inspector's input list offers the visible ones by the names they show as, and with Shift+Alt held, the
  choice goes to every selected MIDI and instrument track in one undo step (p. 348, `tests/inspector_tests.cpp`). The
  audio thread plays such a port through a buffer of its own (`PortInputs`, up to 8 ports at a time, by the hash of
  the key that `RenderChannel::midiPort` has): `MidiPorts::take` puts each message of a port that a track plays there,
  after its MPE input, as well as into all MIDI inputs if the port belongs to them.
  While a track monitors or is record-enabled, it plays what comes from its MIDI input (MIDI thru), after what
  `midi.inject` played into it ([midi-injection.md](midi-injection.md)); injected MIDI always reaches it, as if it came
  from its input. When its MIDI thru goes off (record enable and monitor off, or `midiInput` set to `none` or
  `chordPads`), the keys and pedals held through it are released (`MidiSequencer::thru`), so that no note hangs until
  the next stop.
- **Record enable follows the selection** (#2887, pp. 336, 1600). The project window tells the engine its selected
  tracks with `recording.followSelection` whenever they change. With the user setting `editing.recordSelectedMidi`
  (Enable Record on Selected MIDI Track, on by default) the MIDI and instrument tracks newly selected are
  record-enabled, so a new instrument track plays the keyboard at once, and go off again when they are no longer
  selected; `editing.recordSelectedAudio` (off by default) does the same for audio tracks. A track enabled with its
  button stays enabled, and one switched off with it, also through a link group, a VCA fader or Q-Link, stays off until
  it is selected anew. It is a state of its own in the channel (`Channel::recordFollows`), which isn't compared or
  saved, so it makes no undo step, comes back with none and doesn't mark the project as modified; frozen tracks are left
  alone. While the transport records or counts in, the selection waits: the recording keeps the tracks it started with.
  Tests: `tests/midirecording_tests.cpp`, `tests/tracklist_tests.cpp`.
- **Inputs that go** (#2938). `MidiPorts` keeps, per input, the notes and pedals (CC 64, 66 and 69) held in all MIDI
  inputs and at the tracks that play the port alone, and the chord pads' remote keys held on it. When the input closes
  (unplugged, hidden, no longer a remote control's input), an entry behind its last message in the input queue makes
  the audio thread release them, as the input's own releases would: at instruments and MIDI outputs, in recordings and
  at the chord pads. The same entry for every input starts the queue when an audio device starts, open inputs too, as
  what came in while none ran is dropped, releases included. When the input leaves all MIDI inputs (`midi.setPort`
  `inAllInputs` false), what it holds there ends, not what it holds at a track that plays it alone. A note, pedal or
  remote key that another input holds too stays until that one releases it. Tests: `tests/mididevice_tests.cpp`, and
  `tests/midirecording_tests.cpp` with an instrument and a recording.
- **What records.** A MIDI or instrument track records while the transport records if it is record-enabled and enabled:
  everything its MIDI input plays, injected or from the ports, with a MIDI 2.0 input port's note-on attribute kept for
  the track's articulation map (`recording.add`, [articulation-maps.md](articulation-maps.md)). The tracks are those
  armed when recording starts. With the chord track record-enabled, the tracks that only monitor record too, but only
  into chord events ([chord-track.md](chord-track.md), reference manual p. 1345). Input belongs where the transport
  plays the frame it comes at, without the record offset that audio input has: the instrument plays it there, and the
  recording puts it there (`PlayedPositions::recordedAt` at its frame). The acceptance test injects notes through
  `midi.inject`, records them, and plays them back to find each note at the frame it was played at, for several block
  sizes (`tests/midirecording_tests.cpp`).
- **Off the audio thread.** After `midi.inject`'s messages and the MIDI thru are in the sequencers' inputs, the audio
  thread hands them to the recorder's disk thread in MIDI chunks (`Recorder` in `src/engine/audio/recorder.h`), one per
  run of consecutive positions, through the same lock-free queue as the audio chunks, so the disk thread sees MIDI and
  audio in the order they happened. Chunks come from a pool of 256 allocated when the device opens, each with room for
  256 events; a block with more input for a run goes on in further chunks with the same frames. Input that finds no free
  chunk is lost; what a recording loses is counted (`Recorder::droppedMidi`) and announced as it ends
  (`recording.inputLost`, [recording.md](recording.md)). A start, a lap or an end that finds none is sent again with the
  next block. A chunk goes only where input comes, where a recording starts or
  ends and where its positions jump (a cycle lap); the disk thread counts the device frames in between, so even an
  offline render, which runs far ahead of the disk thread, doesn't run out of chunks. The disk thread pairs each note-on
  with the next note-off of its pitch and channel into a note (`MidiTakeBuilder`); a note-on of a pitch that sounds ends
  it first, and notes that still sound when a cycle lap or the recording ends end there. Other channel messages become
  controller events; with MPE input, those of the notes' channels become their per-note expression
  ([note-expression.md](note-expression.md)).
- **SysEx** (pp. 351, 1256-1257; #3373) records as it came in, up to 64 KiB a message (`controller.add`'s `sysEx`), also
  into the retrospective buffers, which keep 4 MiB of it each. An input hands on a message longer than 32 bytes, such as a
  dump, in pieces ([sync.md](sync.md#sysex-input-and-output)); `MidiPorts` puts them together (`midi::SysexAssembler`)
  into one event, whose bytes stay valid for at least a second, as a track that ran ahead of the device takes its input
  a little later. The recorder's audio thread copies the bytes into a ring (`graph::SysexRing`, 1 MiB) that the disk
  thread empties; a message that finds no room counts as lost input. `recording.get` and `recording.changed` leave the
  bytes out. MIDI thru leaves SysEx out by default (`midi.thruFilter`), as a dump echoed to its device confuses it (p.
  1256). Tests: `tests/sysex_tests.cpp`, `tests/midirecording_tests.cpp`, `tests/midi_tests.cpp`.
- **Latency compensation** (pp. 350, 1616). MIDI and instrument tracks have a `latencyCompensation` switch
  (`channel.set`, saved with the project, undoable and refused on track types that cannot play MIDI, where it is false):
  the track list control of that name, which the track controls settings dialog offers for MIDI and instrument tracks
  and which is disabled where it does not apply, the inspector's Basics button, and the initial value of new tracks from
  the user setting `midi.latencyCompensationDefault` (ASIO Latency Compensation Active by Default, on by default, on the
  Record > MIDI preferences page; changing it leaves existing tracks as they are). While the switch is on, recorded
  notes and controllers move later by the current latency, the device's output latency plus the main mix's path latency
  that `audio.get` reports for the recording path: MIDI input timestamps and controller input written to automation
  tracks take the same compensated positions, so takes, cycle laps, retrospective buffers and `recording.add` line up
  what was played with what was heard during recording (`tests/midirecording_tests.cpp`,
  `tests/ccautomation_tests.cpp`). With the switch off nothing changes.
- **Takes and parts.** Each run of consecutive positions is a take, as for audio. When the recording ends, the
  recorder hands each track that recorded anything to `recording.add` with its takes, notes and controller events in
  project samples. A recording of MIDI tracks only runs `recording.add` at once; with audio tracks, the MIDI tracks
  join the audio recording's `recording.add`, which ends later by the record offset. A cycle recording mixes every
  lap into one part by default; the MIDI cycle record modes decide otherwise ([cycle-recording.md](cycle-recording.md)).
- **While recording** (#2884). `recording.get` and `recording.changed` ([recording.md](recording.md)) also list the
  MIDI and instrument tracks that record: their takes, the notes and controller events so far, and the notes still held,
  with `held`. The recorder's disk thread announces them at most every 40 ms while input comes, less often the more
  events there are. It hears of a take only when input comes, so `recording.get` ends a take that goes on
  (`recording`), and its held notes, where the transport plays, and the event display at the project cursor, where it
  draws them as growing parts ([event-display.md](event-display.md)). A track that overdubs note expression
  ([note-expression-setup.md](note-expression-setup.md)) gets no part and isn't listed. A recording that recorded
  nothing, or that Re-Record threw away, ends with a `recording.changed` without tracks. Tests:
  `tests/midirecording_tests.cpp`, `tests/eventdisplay_tests.cpp`, `tests/noteexpression_tests.cpp`.
- **MIDI record modes** (p. 352). `transport.set` with `midiRecordMode`, which `transport.get` reports and the
  Transport menu's MIDI Record Mode sets: `newParts` (the default) puts the recording into a part of its own from the
  first take's start to the last one's end; `merge` adds it to the first unlocked part on the track that this range
  overlaps, which grows to hold it (normal sizing: its events stay where they are); `replace` does too, after it
  removed the notes that start and the controller events that lie in the range from every unlocked part it
  overlaps.
- **Record in Editor** (pp. 349-350, 1191, 1244; #3373). While a key, drum or list editor is open with the view's
  `recordInEditor` on (`editor.set`; the toolbar's Record in Editor button), what the active part's track records goes
  into that part with the MIDI record mode `merge` or `replace`, wherever the recording lies: a recording outside the
  part's borders enlarges it to the notes and controller events recorded (whole bars with `midi.snapPartsToBars`), not
  to where the recording started. With `newParts` the button has no effect. The laps of a cycle all go into the part,
  whatever the cycle record mode (p. 352). `replace` replaces there what the user setting `midi.replaceInEditors` says
  (Replace Recording in Editors, p. 1616): `none` (the default), `controllers` or `all`. The track still has to be
  record-enabled, as for every recording. The views give `Project::recordParts`, the recorder takes the part from it as
  the recording starts (`MidiRecordTrack::part`), and `recording.add` gets it as the track's `part`; a part that is gone
  or locked by then is left alone, and the MIDI record mode decides alone. As with Solo Editor, the button counts while
  the editor is open, whichever window has the focus; of several editors with parts of one track the editor window's
  counts, then the lower zone's. With the preference 'Edit Solo'/'Record in MIDI Editors' Follow Focus (p. 1595,
  `editing.soloRecordFollowFocus`, off by default) both pause while the project window has the keyboard focus outside its
  lower zone and the in-place editors: `AppUi::updateEditorSuspension` follows the focus, a menu's aside, and tells the
  engine with `editor.suspend`. A recording that runs keeps its part. Tests: `tests/midirecording_tests.cpp`,
  `tests/sequencing_tests.cpp`, `tests/midieditorkeys_ui_tests.cpp`.
- **Length Adjustment and reset events** (pp. 350, 1610; #3373). `midi.lengthAdjustment`, in ticks of 120 per sixteenth
  note (0, off, by default), shortens a recorded note that ends less than that before the next one played after it with
  the same pitch and MIDI channel, after the auto quantize; notes that sounded together, as those of several cycle laps,
  stay. `midi.insertResetEvents` (off by default) puts a Reset All Controllers (CC 121) on the last sample before
  the end of each recorded part, on every MIDI channel recorded, so that it plays in a cycle that ends with the part,
  and before the controllers that a part right after it starts with. `recording.add` applies both, so also to an
  inserted retrospective recording.
- **What MIDI thru plays** (pp. 1613, 1615; #3373). `midi.thruFilter` (`types`, the MIDI Filter page's Thru section)
  leaves message types out of MIDI thru, which are still recorded, by default SysEx; `midi.recordFilter`'s channels and
  controllers are left out of both, but for SysEx, which has no channel. With `midi.recordEnableThru` off (Record-Enable allows MIDI Thru, on by default) a record-enabled
  track plays its MIDI input, the chord pads too, only while it monitors, but records it all the same. The input still
  reaches the track's sequencer, its input transformer and the MIDI inserts above the divider, as the recorder takes it
  there; only what plays on is left out (`MidiSequencer::playsThru`). The release of a key or pedal that sounds always
  plays, and so does what `midi.inject` plays, such as the editors' acoustic feedback, with its per-note
  expression. The one exception are MIDI inserts above the divider on a track that monitors or is record-enabled: what
  they play for injected MIDI is filtered as MIDI thru is. Other tracks have no MIDI thru, and nothing is left out
  there.
- **Preferences.** User settings: `midi.snapPartsToBars` (on by default) makes recorded parts start and end at whole
  bars (p. 1616); `midi.recordCatchRange` (ms, 0 by default) records input that came that long before recording started
  at its start, unless it came before or during an earlier recording of the track, whether that one caught it or not
  (outside its catch range, left out by the record filter, with a catch range of 0, or to a track that only monitors
  while the chord track records). Input from before the audio device was set again is left out too (p. 1616);
  `midi.recordFilter` leaves message types (notes, controllers, pitch bend, channel and poly pressure, program changes,
  SysEx),
  MIDI channels and controller numbers out of recordings (MIDI Filter, Record, Channels and Controller, p. 1613), the
  types while they still play. A controller that CC Automation Setup sends to an automation track
  ([automation.md](automation.md)) is recorded when the catch range takes it from before the start, and written onto the
  automation track only while the transport records: the audio thread queues controller input only then, so the input
  from before the start stays in the part. `midi.latencyCompensationDefault` (on by default) is the initial value of new
  MIDI and instrument tracks' latency compensation switch (p. 1616).
- **Auto quantize** (p. 353). With the project's auto quantize switch (`quantize.set` with `autoQuantize`, the transport
  bar's MIDI Auto Quantize section), `recording.add` quantizes the recorded notes with the project's quantize settings,
  as `quantize.apply` does, so `quantize.reset` brings back what was played.
- **Retrospective recording** (pp. 353-356). MIDI input that a track doesn't record, in stop mode or during playback,
  also that of a track that only monitors while the chord track records (it makes chord events, no part), goes into its
  retrospective buffer on the disk thread, which keeps the last `midi.retrospectiveEvents` events (10000 by default; 0
  keeps none; then only the catch range's input is kept, for the next recording's start). `midi.insertRetrospective`
  inserts a track's buffer as one part through `recording.add` in the new parts mode, without chord events
  (`chordEvents` false): input from playback where it played, input from stop mode at the project cursor with its
  timing. Playback that jumps back ends the notes held across it, at a cycle lap at the right locator. Input after an
  insert (one that succeeded: a failed one keeps the buffer as it was) starts the buffer afresh, and so does input in
  stop mode while the buffer holds input in stop mode, when it comes over 30 seconds after the last input, from playback
  or not (p. 354). On the next audio device, the first input in stop mode leaves out only the earlier devices' input in
  stop mode, which the insert can't place against the new device's: the recorder counts the buffers' frames on across
  devices, as each device counts its own from 0, which leaves out how long the old device ran. Input during playback
  stays, before or after the device change, as the insert places it where it played (`tests/midirecording_tests.cpp`).
  `midi.insertRetrospective` with `cycle` is Insert as Cycle Recording (p. 355): only the input from playback, one take
  per cycle lap, inserted as stacked parts on lanes of their own, all but the last muted (`recording.add`'s `cycleMode`
  stacked). Laps after the first start at the left locator, and those playback left end at the right one; it needs input
  from at least two laps. A lap is where the audio thread jumped from the right to the left locator: the transport marks
  the segment that starts there (`graph::TransportSegment::lap`), `PlayedPositions::lapAt` counts the laps per device
  frame, and each input event keeps its count (`RetrospectiveEvent::lap`), so a locate back while playing, with cycle
  mode or without, starts no lap (#2067). Each start of playback after a stop is a playback pass (`PlayedLap::pass`),
  which ends the notes held where the pass before stopped (`PlayedLap::stopped`), or at the right locator if that pass
  cycled after its last input (`PlayedLap::stoppedLap`, `PlayedLap::stoppedRight`). That is the pass of the track's
  input before, also when passes without input on the track came in between, e.g. one played just to listen: the audio
  thread keeps where the last 16 passes stopped (`PlayedPositions::stops`), and the recorder gives an event that comes
  after such passes the stop of its input's own pass, or ends at that input once the pass is no longer known (#2157).
  A pass begins a lap too when it and the pass before played in cycle mode (`graph::TransportBlock::cycle`,
  `PlayedLap::cycle`), from where playback starts, not at the left locator, and the lap before ends where playback
  stopped; linear passes are one lap, as Insert as Cycle Recording is for input captured with cycle mode on (#2096).
  `midi.getRetrospective` says how many events a track's buffer holds and from how many cycle laps of playback
  (`cycleLaps`); the inspector's pop-up asks it when it opens and enables Insert as Cycle Recording only for two or
  more, as the answer to that opening says (#2096). The laps' locators are the ones each lap jumped between, which the
  audio thread keeps with it (`PlayedLap`), not the ones when the insert runs (#2096). `midi.clearRetrospective` empties
  one track's buffer or all of them; the Transport menu's MIDI Retrospective Recording > Empty All Buffers runs it for
  all (p. 356). The Retrospective Recording button among the inspector's top buttons of a MIDI or instrument track opens
  its pop-up menu (pp. 354-356): Insert as Linear Recording, Insert as Cycle Recording and Empty Retrospective Record
  Buffer, for that track (`tests/inspector_tests.cpp`).
- **Insert MIDI Retrospective Recording in Editor** (pp. 355, 1191, 1245; #3373), a button of the key, drum and list
  editors' toolbars, inserts the buffer of the active part's track into that part: `midi.insertRetrospective` with
  `part`, through `recording.add`'s `part` in the merge mode. Input from playback goes where it played, input from stop
  mode to the project cursor, and the part grows to hold it. A locked part is refused, which keeps the buffer. Tests:
  `tests/midirecording_tests.cpp`, `tests/midieditorkeys_ui_tests.cpp`.
- **Insert from All MIDI Inputs** (#641, p. 354). What came in at all MIDI inputs, before the tracks' routing (the
  audio engine's block of all inputs, which MIDI thru plays to the tracks), goes into a retrospective buffer of its own
  (`Recorder::process`, the buffer of channel 0), kept as the tracks' buffers are, whatever the tracks' MIDI inputs,
  monitor and record enable. `midi.insertRetrospective` with `allInputs` inserts it into the track instead of the
  track's own buffer; Empty All Buffers empties it too. Transport > MIDI Retrospective Recording > Insert from All MIDI
  Inputs runs it for the first selected MIDI or instrument track (`track.insertFromAllMidiInputs`). Tests:
  `tests/midirecording_tests.cpp`, `tests/mainmenu_tests.cpp`.

## Not yet

SysEx events of tracks don't reach MIDI output ports, neither from playback nor from MIDI thru: only plugins get them, so
a recorded dump can't be sent back to its device yet (p. 1257).
