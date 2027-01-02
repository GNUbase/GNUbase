# Transport and playback

The transport, and how audio, MIDI and instrument tracks play. The processing graph they run in is in [architecture.md](../architecture.md).

- The **transport** (`Transport` in `src/engine/audio`) holds the project cursor, the left and right locators and the
  playback modes. Commands (`transport.play`, `stop`, `toggle`, `record`, `locate`, `set`, `setSelection`, `get`,
  `playProjectRange`, `exchangeLocators`) send requests through a lock-free queue; the audio thread applies them at the
  start of its next block, or the command thread right away while no device runs. For every block it hands the graph a
  `graph::TransportBlock`: whether it plays and records and, while playing, segments of consecutive positions. In cycle
  mode a segment starts at the exact sample where playback reaches the right locator and jumps to the left one, so loop
  points are sample-accurate for any block size; with the right locator before the left one the range is skipped
  instead. In arranger mode the active arranger chain decides where playback goes instead of the cycle
  ([arranger.md](arranger.md)). Processors read the block from `ProcessContext::transport`; the built-in `positionProbe`
  outputs each frame's position, so tests check where every frame played. `transport.toggle` with a `setting` switches
  cycle, punch in and out, the metronome or recording, and `transport.locate` with `by` moves the cursor by seconds, as
  transport bar's buttons and keys do ([transport-bar.md](transport-bar.md)); the metronome switch turns the click on
  ([metronome.md](metronome.md)). Every transport command emits `transport.changed`. `transport.record` from stop counts
  in first when the count-in is on, and playback starts at the exact sample where it ends
  ([metronome.md](metronome.md)).
- **Start modes and Play Project Range** (#2695, reference manual pp. 301-303): `transport.set` `startMode` is `cursor`
  (the project cursor), `cycleStart` (the left locator), `selection` (the project window's selection start; refused and
  unchanged without one) or `selectionOrCycleStart` (the selection start, else the left locator); return to start
  position on stop is `returnToStart`, which `transport.toggle` switches too. The UI keeps the project window's selection current with
  `transport.setSelection`: the selection range's start and end in project samples, else the selected events' earliest
  start and latest end, and the tracks they are on; a range of no length gives way to selected events. It changes no project, but it is a command, not a query: it is in
  `engine.commandLog`, which shows the selection a later `transport.playProjectRange` used, and MCP doesn't call it
  read-only. The UI binding sends it with `sendState`, which doesn't send a drag's waiting steps first.
  `transport.locate` goes to the selection's bounds with the targets `selectionStart` and `selectionEnd`, refused
  without one, and `event.locateNext` and `event.locatePrevious` go to the next or previous start or end of the audio
  events and parts and MIDI parts on `tracks` (#2886, p. 302); without a further one the cursor stays and `event` is null.
  `transport.play` starts from the selected start mode less `preRoll`,
  and a play request can stop at a position, at its exact sample and through cycle mode. `transport.playProjectRange`
  runs Transport menu's Play Project Range commands for that selection: start at or stop at the selection bounds, play
  two seconds up to the selection start or end, play the selection, loop the selection (setting the locators and cycle),
  and the two solo variants, which temporarily solo the selection's tracks while playing and restore the channels' prior
  solo states when playback stops, without an undo step. Those four are refused while the selection has no length, as
  after a click with the range selection tool, and change nothing then. What writes the project to a file meanwhile (`project.save`,
  `project.saveNewVersion`, auto save, `project.saveTemplate`, `project.backup` and `arranger.flatten` into new projects) takes the solo states from before
  the playback, so a file never has the temporary solo. The selection pre-roll and post-roll items (p. 303) are still
  to come.
- **Punch in and out, pre-roll and post-roll** (#102, reference manual pp. 318-319, 336-338) are transport settings
  (`transport.set`). By default `lockPunchToLocators` is on, Lock Punch Points to Locators: the punch points are the
  locators, and `transport.get` reports them as the effective `punchInPosition` and `punchOutPosition`. With the lock
  off they have positions of their own (`punchInPosition`, `punchOutPosition`, in samples or `"cursor"` for the cursor,
  validated and bounded like the locators), independent of the locators; positions given while the lock is on are ignored, and
  `transport.toggle` with `lockPunchToLocators` switches the lock. Punch recording, cycle laps, pre-roll and post-
  roll, stopping after a punch out, a locate while recording, and Lock Record all use the effective punch points. With
  `punchIn`, playback that reaches the punch in position starts recording there, at the exact sample, also on every
  cycle lap; with `punchOut`, recording that reaches the punch out position ends there and playback goes on. In a cycle
  that punches in again the recording stays open instead, and its takes come with `recording.added` when it ends
  ([recording.md](recording.md)), so a client waits for that event before `project.save`. With the user setting `audio.stopAfterPunchOut` (the reference's Stop after Automatic Punch Out preference, off by default; the
  engine hands it to the transport) playback stops after an automatic punch out, `postRollAmount` samples later if
  `postRoll` is on, unless it cycles (cycle on with the locators apart, which arranger mode ignores); it stops at that exact sample, the rest of the block silent as after Pause After
  Repeats, and the cursor goes there (or back to the start with `returnToStart`). Recording again during the post-roll
  doesn't stop. With `preRoll`, playback starts `preRollAmount` samples before the cursor (not before the project
  start), and `transport.record` from stop starts recording at the cursor, or at the punch in position with `punchIn` if
  that comes later. If a cycle would jump back before playback gets there, recording starts where the pre-roll starts,
  or with `punchIn` at whichever comes later, that or the punch in position. A locate while recording waits for its
  start, during the pre-roll or for the punch in, after `transport.record` from stop or while playing, moves the start
  by the same rule: recording starts where the locate goes, or with `punchIn` not before the punch in position (#588).
  The amounts go up to an hour at 768 kHz, and positions (the cursor, `transport.locate`, `audition.scrub`, the locators
  and the punch positions) up to `g_maxPosition`, 2^48 samples: the commands refuse more, and the transport clamps
  whatever reaches it, such as the end of a project with an event past it, which `transport.locate` cues at the clamped
  position and which can't overflow however long the events are (#596), so nothing on the audio thread overflows;
  `transport.locate` `by` stops there as it stops at 0. In a cycle that skips the range the record start lies in,
  recording starts at the left locator, where playback lands, and recording started by hand during the pre-roll cancels
  the waiting start. Built-in processors behind the plugin wrapper see which segments record too. `returnToStart`
  returns to the cursor. `transport.record` answers with what the audio thread will do, so `recording` is false while it
  waits for the record start, and `recordWaiting` is true until then, in `transport.get` and `transport.changed` too,
  from the transport's `recordWaits()` (#2039); `transport.toggle` `record` then cancels the recording that waits for
  its own start instead of starting it at once (#583), and playback goes on; with `punchIn` on, playback still punches
  in at the punch in position. `audio.stop` takes over what the audio thread did on its own until the device stopped, as
  `audio.render` does after rendering, since the cue thread ends without a last look. Each segment of the transport
  block says whether it records, so punches split segments like cycle jumps; `PlayedPositions` keeps it per frame for
  the recorder, and plugins get it as `plugin::Transport::Recording`.
- **What the transport keeps** (#2881, reference manual pp. 313-319). The project file has the cursor, the locators,
  cycle, the punch settings and the pre-roll and post-roll (`TransportState`, [project-files.md](project-files.md)); the
  start mode, return to start position and the audio and MIDI record modes are the user's, in the settings
  `transport.startMode`, `transport.returnToStart`, `transport.audioRecordMode`, `transport.midiRecordMode` and
  `transport.midiCycleRecordMode`, which `transport.set` and `transport.toggle` write and the transport follows. A new
  tempo map or sample rate keeps the cursor, the locators, the punch points, where playback started and stops and
  where a count-in's recording starts at their musical positions (`Transport::retime`), and `transport.changed` announces it. The transport holds samples; a
  position on a grid of quarter notes down to 128ths and their tuplets is taken for exactly that position
  (`time::gridTicks`), so a loop set on bar lines stays on them to the sample, while a position off the grid may round
  by a sample at each change. The command thread sends the change with the generation of the graph program that brings
  the new tempo, and the audio thread applies it, and what was sent after it, in the block that first plays that program
  (`Transport::update`), so locators, cursor and events move together. While recording the cursor stays where it is in
  samples, so that the take isn't torn; the locators move.
- **Changes the audio thread makes on its own**, punching in and out and stopping after a punch out, reach the command thread through `Transport::sync`: once the audio thread has applied every request, it takes over whether the audio thread plays and records. The cue thread sees `Transport::changes` move and posts `transport.update`, which syncs and announces `transport.changed`; `audio.render` syncs when it's done. The cue thread takes its starting count before the device starts, so a change the audio thread makes before the thread first runs is announced too (#1886): a test holds the thread back at its start (`Engine::setCueStartHook`, `tests/testutils/heldcuethread.h`) until the audio thread has punched in (#1889).
- **Audio tracks** play their audio events from disk streams (`Playback` and `TrackPlayer` in `src/engine/audio/playback.h`). When the graph is rebuilt, each audio track gets a **playlist**: its events in the project's samples, sorted and cut where they overlap. Where events overlap the one added last (the highest id) is in front; muted events don't play, and whether they hide what lies behind them follows `editing.treatMutedAudioLikeDeleted` ([comping.md](comping.md)): on, the default, a muted event hides nothing, and off, it keeps its place in the stack and silences what lies behind it. The playlist has **layers**: layer 0 holds what is in front, the layers behind it the parts of hidden events that still sound during a crossfade or an auto crossfade. A hidden event plays behind only where transitions active there join it to the event in front: where that is its partner in a transition, or is joined to its partner by further transitions, as when a third event takes the front during a crossfade. Along the way it takes the fades behind the front of each link, so what plays behind an event fades out and in with it; once they have faded it out, it stays silent until the event in front changes or a fade brings it in again from silence. An event placed over a crossfaded join hides both events as far as its own transitions reach. A track plays at most a few events at once. The audio thread renders each layer into a buffer of its own and adds the layers up front first, so a sum of several events is bit for bit the same for every block size. Each entry carries its **gain ramps** (fades, clip fades, crossfade halves) in the project's samples, built with the playlist, and the audio thread multiplies its samples by them sample by sample, without allocating; the curves are in `src/engine/audio/fades.h`. Mirrored ramps over the same range add up to exactly 1, so a crossfade between two halves of the same audio passes it through unchanged. A clip at another sample rate is converted by its disk stream, and its offset and length are scaled to the project's rate. A clip's channels go one to one to the track's channels, a mono clip goes to all of them, extra clip channels are left out; a mono track reaches a stereo bus through the graph's mono-to-stereo mix.
- **Pieces of a split** (#2965) play as the event they were cut from. A split puts the piece after it at the split and cuts the clip at a whole frame, so with a clip at a lower sample rate than the project's the piece before ends up to half a clip frame before or after the split, and the clip's frame at the split rounds to a sample off. `makePlaylist` (`joinPieces`) ends each piece where the next one starts and lets that one go on from the frame the one before stops at, up to where the whole event ended, so one voice reads through all of them and they sound exactly as before. An event that its audio part cuts plays up to the part's end. A piece that is stretched or transposed (its own Transpose, a root key or a transpose event) has a stretcher of its own, which starts at the piece's start: there `joinPieces` only lets the piece before play on up to the next one, also where only one of the two is transposed. So the pieces meet without a gap, but the audio at the seam isn't the same to the sample.
- Each audio track has 16 **voices**: disk streams of its clips. The command thread positions them ahead of playback ("cueing") at every point where playback enters an entry: the cursor, the start of each next entry whose clip doesn't simply continue the one before, and the left locator after a cycle jump. The audio thread takes the voice that is waiting at the frame it needs, so events and cycle jumps start at their exact sample; within an entry it reads on from the same voice. A voice that isn't there in time, or a late disk stream, leaves silence, counted as `playbackDropouts` in `audio.get`. Cue and audio thread hand voices over by compare-and-swap on each voice's state: a cue repositions a voice only if the audio thread hasn't started reading it since the cue looked, and the audio thread skips a voice that a cue is repositioning. A locate while playing, or an audition that replaces another, cues exactly at the new position while the audio thread still plays on from the old one until it goes there (`Cue::playsOn`): the voices it reads, those waiting where it plays on from (the position of a locate that still waits for the audio thread) and those waiting where it enters entries in the next half second stay where they are, also when one of them is at exactly the new position, and the cue takes other voices, so that neither position drops out. Offline rendering, where nothing plays on between blocks, reuses them.
- **Cues whose points repeat.** A cue positions voices at the points along the playback path it looks ahead over,
  and keeps the voices waiting at them by their exact clip frame even when the cursor's proximity check has kept them
  already. A cycle shorter than the cue's slack (0.1 s), which is also shorter than the read-ahead lead at high levels,
  repeats the loop's points within the cue's window: a point must not count as missing because its waiting voice was
  kept by the cursor, or every freed voice would be cued to the first point alone and another entry would run out of
  voices and drop out. `tests/playback_tests.cpp` cues such a cycle from near the right locator while the audio thread
  plays it.
- **A block that ends while a cue runs.** A cue reads where the tracks that read ahead have got to (the read-ahead
  position) before it reads the voices. A chain can finish the block it is processing between the two, and the voice
  it was reading belongs to that old position both before and after the block: the position read first matches the
  voice before the block at its first frame and after it one block on, so the voice stays kept rather than taken for
  a free one and cued elsewhere, which would leave the chain's next block without a voice. `tests/playback_tests.cpp`
  holds the disk so that a repositioned stream cannot fill meanwhile.
- Offline rendering (`audio.render`) cues and then waits until every voice's buffer is full before each block, so it never drops out and renders the same samples every time. In real time a cue thread cues the next two seconds every 5 ms; `transport.play` and `transport.locate` cue the start position first and wait up to two seconds for it. From a start's exact cue (play, or a recording from stop) until the audio thread has applied its request, the cue thread cues at that start rather than at the cursor, which a pre-roll or a start at the left locator leaves elsewhere, and while counting in at the count-in's start: each as a start (`Cue::starting`), which keeps the voice the audio thread may start reading meanwhile, as for a playing transport, but gives an entry there without a voice one at the start itself, not ahead. From just before a locate's exact cue until the locate is sent, the cue thread cues as the locate does, exactly at its position and keeping the voices the transport plays on from (`Cue::playsOn`), not for the old position, which would take the voice just cued there wherever the old position needs a new one, as for an event's start coming into its two seconds (#1136); a test holds the locate between the two (`Engine::setLocateCuedHook`) while the cue thread runs. The audio thread may play on while the command thread already takes the transport for stopped: until it applies a stop that was just sent, and after a record off that only punches out because the count-in ended before the command thread saw it. Both the cue thread and the exact cues (`transport.locate`, `transport.play`, a recording from stop) go by what the audio thread published (`Transport::rolling`): the cue thread cues as for playing, and an exact cue keeps the voices the audio thread reads (`Cue::playsOn`). A cue that took one would leave the blocks until then silent, counted as dropouts. The cue thread reads what it cues from (the transport's play state and settings, the arranger plan and a start the command thread cued) under a lock it holds only for that, so what only updates that state doesn't wait for a cue to open its streams: most transport commands once sent, the transport's sync with the audio thread, and a rebuild's new arranger plan. The rest still waits for a cue in progress: opening streams holds the playback's own lock, which a rebuild's new tracks and the command thread's exact cues (`transport.play`, `transport.locate`, a recording from stop) take too. A second lock, which the cue thread holds while it cues and a start or a locate takes before it announces itself, orders the two: a cue the cue thread made for the transport before the start or the locate can't come after its exact cue. Real time and offline rendering produce the same samples as long as the disks keep up.
- **MIDI and instrument tracks** play their parts through a `MidiSequencer` per channel (`src/engine/audio/sequencer.h`), the channel's processor. It reads the channel's notes and controllers from an immutable sequence that the command thread publishes after every change, and turns the transport's segments into events at their sample offset: at one sample note-offs first, then controller events, then note-ons, so a note that ends where the next one starts is retriggered cleanly. It keeps every sounding note with its end and sends its note-off even if the note was edited or removed meanwhile. A stop, a locate and a cycle jump end all sounding notes at their exact sample. See below for chasing. An instrument channel (`InstrumentChannel`) runs its sequencer, adds the events of the MIDI channels routed to it and feeds them to its instrument. Each source's events keep their order, so a note of no length from live input or a plugin arrives as sent; between sources, note-offs come first at one sample, then the other events, then note-ons. When the MIDI channels fill an instrument's input in one block (1024 events), a note-off takes the place of the latest other event, so no note hangs. Sequencers and instruments are kept per channel across rebuilds, so editing never cuts a sound; when a MIDI track is routed elsewhere, the instrument releases the notes it still holds. SysEx events point into the sequence, which stays alive until the next block.
- **Track delay** (#2930, reference manual pp. 171-176): `channel.set` `delay` plays the events of an audio, MIDI or
  instrument track later by that many milliseconds, or earlier if it is negative, -2000 to 2000, 0 by default. It is
  saved in GNUbase's part of the project file; the manual gives no range, this one is ours.
  - `compile` in `rendersnapshot.cpp` moves the channel's events (audio events with their fades, notes, controllers,
    note expression, the parts that limit the chase, the chord track's notes on the track) by whole project samples, the
    same everywhere, whatever the tempo. Everything that plays the snapshot (real time, offline, mixdown, render in
    place, freeze) has the same positions, and playback sounds as if the events had been moved there. Without a delay
    the snapshot is what it was. The events in the project, automation, live input, monitoring and the metronome don't
    move; plugin delay compensation is separate and comes on top.
  - **At the project's start** nothing plays earlier: audio that would is cut and plays on from there, notes start there
    with their length and expression, as with a sound slot's Attack Compensation, which adds to the delay, and of the
    controllers the last of each kind goes out, but every SysEx event, parameter number and data entry (CC 6, 38 and 96
    to 101), so that RPN and NRPN sequences keep their meaning. Notes of one pitch held there play in the order of their
    times. There is no limit on what goes out: a block takes 1024 events, so more than that before the start, say a
    dense curve of data entries, fill the first block, which then skips the notes at the project's start.
  - **Starts, locates and cycle jumps** find the events where they play. A note that a negative delay moved before the
    left locator is chased like one that starts there, and notes just after the right locator play before the jump. A
    note that then ends before the left locator doesn't sound in the cycle, and with note chasing off
    (`midi.chaseNotes`) neither does one on the left locator that a negative delay moves before it.
  - **Recording** on a track with a delay puts takes where they were played, as live input isn't delayed. They then play
    with the delay as the track's other events do, so not where they were heard while recording. Overdub Note Expression
    ([note-expression-setup.md](note-expression-setup.md)) does go by what was heard: the values go into the notes that
    the delay played there, so that they play again where they were heard. The delays of a layered instrument's layers
    and a sound slot's Attack Compensation don't count there.
  - A **layer** of a layered instrument plays with the source's delay and its own
    ([layered-instruments.md](layered-instruments.md)). A **frozen** track's delay is in its freeze file and can't be
    changed until it is unfrozen, nor that of a MIDI track that plays into a frozen instrument track through its output.
    That of a track that plays a frozen one otherwise, a MIDI track through a MIDI send or a layered instrument's source
    with a frozen layer, can change, as its events can: the freeze file stays as it is until the track is unfrozen, and
    what else the source plays moves. Track presets have the delay ([track-presets.md](track-presets.md)). Auditioning and
    scrubbing a track ([audition.md](audition.md)) play its events where they are, without the delay. Notes restart
    modulators ([modulators.md](modulators.md)) where the delay plays them. Links between channels don't pass it on.
    Freeze MIDI Modifiers writes the delay into the events ([midi-modifiers.md](midi-modifiers.md)), and MIDI file export
    can write them where it plays them ([midi-files.md](midi-files.md), #3101).
- **Chase** (#105): where playback starts or jumps (a locate, a cycle jump), each sequencer sends what is in effect
  there, so instruments sound as they would have if playback had run up to that position. Right after the jump's
  note-offs come the controller events: the last control change of each channel and number, the last program change and
  the last pitch bend of each channel before the position, in time order (at one position control changes first, so a
  bank select precedes its program change). A kind with an event at the position itself, on any of the tracks chased,
  isn't chased: that event plays there. Then the controller events at the position, then the notes that sound there: of
  each channel and pitch the last note that started before the position, with its velocity, if it hasn't ended, so a
  pitch that started again sounds as the later note, and with its per-note expression as it is there (#1516,
  [note-expression.md](note-expression.md)); then the notes that start there. A locate while stopped sends the
  controller events alone, up to and including those at the cursor (a program change on a part's first tick), so the
  instrument is ready for live playing. The user settings `midi.chaseNotes`, `midi.chaseControllers`,
  `midi.chasePrograms` and `midi.chasePitchBend` (all on) choose what is chased; channel and polyphonic pressure and
  SysEx aren't, nor are data entry (controllers 6 and 38) and the parameter numbers (98-101) on their own, which mean
  something only in their order; a registered or assignable controller is chased by its number instead, sent as one event
  of its own, which plays as the four control changes (#2331, #737; it goes on in the next block when the four don't
  fit): the last value of each registered and assignable parameter the sequence has, one
  compact chase slot each (`MidiSequence::parameters`), not one per channel and number. The sequencer's chase state
  (`ChaseScratch`) is sized in `setSequence` to the kinds its chase tracks use, its parameter slots included, so it
  keeps no fixed table and chases however many parameters the sequence has. Controller events are chased from the whole
  track, or with `midi.chaseBeyondParts` off only from the MIDI parts under the position; outside parts, then, none,
  except a sound slot's output events, which are the track's and chased all the same
  ([articulation-maps.md](articulation-maps.md), #1521). Each controller event in the render snapshot knows its part
  (`RenderController::part`), so an overlapping part that ended before the position isn't chased. An instrument track
  chases the controller events of the MIDI tracks routed to it together with its own (`MidiSequence::chase`), so the
  latest of each kind wins whichever track it is on; those MIDI tracks chase only their notes into their output. Each
  also chases its own controller events into its strip alone (`MidiSequence::chaseIntoStrip`,
  `ChannelStrip::chaseFrom`), which doesn't send them on: the strip learns from them which pedals its mute has to
  release. Its MIDI sends to other instruments and to ports get that chase too, as nothing else chases there
  (`MidiSequencer::runEffects`), without the track's inserts. A track that its mute button mutes the instrument leaves
  out, and its strip keeps its chase for unmuting
  ([automation.md](automation.md)). The instrument learns the button's state in each block from the automation that
  the track's strip plays there (`AutomationPlayer::buttonMuted`, `ChaseTrack::buttonMuted`), not from its own
  sequence, so after a mute button change the two agree in every block, also while the new sequences, automation and
  graph arrive one after another. A track whose mute lane mutes at the position playback lands on the instrument
  leaves out too, as one its mute button mutes, so an event of it at the landing position doesn't keep other tracks'
  kinds from being chased, and its strip keeps its own chase for unmuting. A MIDI track heard again after playback moved
  while it was muted, soloed out or disabled, or after playback ran while it was soloed out or disabled, is chased in
  the block in which it is heard again, after its channel's values, and so is an instrument track heard again after
  playback moved or ran while it was soloed out or disabled ([track-list.md](track-list.md)). A stop where playback
  ended isn't a move: neither the sequencer nor the channel's automation chases again there. With Reset on Stop off, the
  instrument keeps the controller values the parts played, but those below; with it on, instruments and open MIDI ports reset on the
  first stopped block (midi.resetOnStop, [midi-output.md](midi-output.md)). The command thread indexes every kind of
  event, notes by channel and pitch, controller events by kind, of the whole track, of each part and of its sound slots'
  output events (`ChaseTrack`, `makeChaseTrack`), so the audio thread finds each kind's last event by binary search,
  however long the track. The engine hands the settings to every sequencer (`AudioEngine::setChase`) when it starts and
  whenever `settings.set` or `settings.reset` changes one; the audio thread reads them as one atomic byte. A chase that
  doesn't fit into the sequencer's event buffer goes on in the next blocks, each controller event once; the notes are
  those that sound at the position where they fit. If a new sequence arrives while a chase is still to send, the
  sequencer chases the control changes, programs and pitch bends again there, holding the parameter entries back
  (#2331). Not chased yet: an instrument that a running track gets anew (a new instrument, a MIDI track routed to
  another one) waits for the next jump; a new sequencer (a loaded project, a new track, an undo) chases once the cursor
  moves or playback starts, and editing a controller event before the cursor while stopped doesn't chase again. The
  index is rebuilt with every graph rebuild; caching it per channel can come when large projects need it.
- **Controls put back to rest** (pp. 352, 1610): at a start, a locate, a cycle jump and a stop, the pedals that hold
  notes (CC 64, 66 and 69), modulation (CC 1) and pitch bend that are away from rest and that nothing sets at that
  sample go back to rest there, so that a pedal whose release playback jumped over doesn't hold the notes on. At an
  instrument that is after the note-offs and before the note-ons; at a MIDI output port the resets go with the port's
  last output, so after the note-ons that its other outputs have at that sample. `ControlReset`
  (`src/engine/audio/transportjumps.h`) does it where the events arrive, over all their sources: in each
  `InstrumentChannel`, and for each MIDI output port in `AudioEngine::sendToPorts`. What sets a control there is the
  chase, a part's event or an automation lane; at a stop the automation lanes of these controls send their value again,
  but not in a block with a MIDI reset (Reset on Stop), after which they stay at rest until playback starts or moves. A
  control that MIDI input holds stays, on every instrument and port its track plays to (`MidiSequencer::liveControls`),
  until the track stops playing that input (its monitoring ends or its input port changes); one that a muted, soloed-out
  or disabled track's strip drops doesn't count. It is followed before the track's inserts, so an insert that changes
  its MIDI channel or its controller hides it from the reset. A MIDI track's mute forgets the values it kept of them, so
  that unmuting doesn't press them again. The setting `midi.neverResetChasedControllers` (Never Reset Chased
  Controllers, off) turns all of this off. Tests: `tests/sequencing_tests.cpp`, `tests/midioutput_tests.cpp`,
  `tests/midirecording_tests.cpp`.
- Processors that follow the tempo read it from the transport block: the audio engine sets `TransportBlock::tempo` from the project's tempo map, which the render snapshot carries, at each block's position.
