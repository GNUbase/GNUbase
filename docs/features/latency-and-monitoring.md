# Latency compensation and monitoring

How recorded input lines up with what played, and how input is heard while it is played (#44, #100, reference manual pp. 340–341, the device settings on pp. 19–20 and the automatic monitoring preference on p. 1623). Recording onto tracks ([recording.md](recording.md), #96) builds on what is here.

- **Device latency.** Every device reports its input and output latency in frames as its driver tells them (`Device::latency`): ASIO asks the driver after creating its buffers, WASAPI adds its buffers to the stream latency. `audio.get` shows them. A driver that says its latencies changed (ASIO's `kAsioLatenciesChanged`) asks for a reset, which opens it again and reads them anew.
- **Latency that changes while the device is open.** Some drivers learn their latency only after the device opens or change it with the graph: PipeWire reports a quantum each way until its ports' `Latency` parameters arrive, and counts in quanta after that. Reopening such a device would start over from the placeholder, so instead of a reset it reports the change (`Device::onLatencyChange`, never on the audio thread), and the engine runs `audio.updateLatency`: it reads the latencies again and, if the record offset changes, hands the new offset to the audio thread through an atomic, which takes it at the start of its next block (#397). The device keeps running: with PipeWire every change of the graph's quantum changes the latency, and a restart would leave a gap in playback and in the recording. The played positions are kept for the largest offset (`g_maxRecordOffset`, 196608 frames: the latency each way and the record shift at their limits, which also bound `recordOffset`), so they don't change with it and input lines up again from the block on which the offset changes. Input that arrives between the driver's change and that block goes where the old offset says. An unchanged offset changes nothing. The handler is set before the engine first reads the latency, so a change in between isn't lost. The dummy device simulates such a driver: `audio.updateLatency` with `inputLatency` and `outputLatency` changes what it reports and its loopback's round trip while it is stopped (`tests/latency_tests.cpp`).
- **Record offset.** The performer hears playback the output latency late, and what they play reaches GNUbase the input
  latency after that; a cable from an output to an input does the same. So the input that arrives at a device frame
  belongs with the audio that went out `inputLatency + outputLatency` frames before. Drivers don't always count their
  converters, so `recordShift` in `audio.setDevice` moves recordings that many frames later (negative: earlier), as the
  reference's record shift does. `adjustRecordLatency` in `audio.setDevice` is the reference's Adjust for Record Latency
  (p. 20), on by default: while it is on, recordings move earlier by the main mix's path latency, the plugin slots and
  strip look-ahead that delay playback, so a take lines up with what the performer heard (p. 340). The offset follows
  that latency as the graph changes, after a plugin is inserted or removed or reports a new latency. `recordOffset` in
  `audio.get` is the result, `inputLatency + outputLatency - recordShift` plus the main mix's path latency while
  `adjustRecordLatency` is on, at least 0 and at most 196608.
- **Where input goes.** The audio thread keeps where the transport played each of the device's last frames, as many as
  the largest record offset plus a block (`PlayedPositions` in `src/engine/audio/transport.h`, `g_maxRecordOffset` in
  `src/engine/audio/audioengine.cpp`), so that a new record offset applies without resizing them. An input frame goes
  where the frame the record offset before it played, not to the cursor minus the offset: input that comes back after a
  cycle jump, a locate or a stop still lands where it played, and so does the last offset's worth of input after
  playback stops. Frames that played while the transport stood are not recorded. `tests/latency_tests.cpp` plays a ramp
  through a limiter's look-ahead and the dummy device's loopback and checks that the input lands where it played with
  the option on and its look-ahead later with it off, that a downmix recording of a group channel lines up with a plugin
  latency on its path (`tests/recording_tests.cpp`), and that the record offset follows a plugin inserted and removed. A
  processed input bus is recorded after its sections and inserts, so what it feeds the recorder is late by the bus's own
  path latency (its limiter's look-ahead and its plugins' latency). While the option is on, the recorder makes up for
  it: it records everything the longest latency among the audio tracks' input busses later and reads the device's inputs
  and the other feeds back by as much, so tracks on processed and on plain input busses line up. Tracks that aren't
  record-enabled count too, so arming one during a recording doesn't split the running takes (`Recorder::process`,
  `tests/recording_tests.cpp`).
- **The dummy device** reports latencies that `audio.setDevice` gives it (`inputLatency`, `outputLatency`). With
  `loopback` its inputs carry its outputs back, the round trip later, as a cable from each output to the input of the
  same number would; the round trip has to be at least a block, since the outputs of the block being processed aren't
  there yet. `audio.captureInput` reads what an input channel recorded at each project position, by the rules above, for
  the device's `captureSeconds` from position 0 (by default 60 s on the dummy device, none on others); a later cycle lap
  overwrites the one before. Any device records this way: the acceptance's loopback test plays a ramp and finds it at
  that very position, sample for sample (`tests/latency_tests.cpp`). The loopback round trips record onto a track
  instead ([loopback-round-trip.md](loopback-round-trip.md)).
- **Monitoring through the graph.** An audio track that monitors hears its input bus: the bus's node feeds the track's
  channel, which plays the input with its events through the fader, panner and output routing like anything else, in the
  same block it arrived in. The monitored signal is late by the device's input and output latency and by the latency of
  the inserts and sections on its input bus, and nothing else (the reference: "The monitored signal will be delayed
  according to the latency value"). The track's own clips play in time regardless of the input bus's latency. Recording
  ([recording.md](recording.md)) takes the input bus, not the channel, so monitoring never changes what is recorded.
- **When a track monitors.** Audio tracks have two buttons, `monitor` and `recordEnable` (`channel.set`; saved with the project in `gnubase.json`, since DAWproject has neither). The monitor button always monitors, in every mode: that is manual monitoring. A record-enabled track monitors as the user setting `audio.autoMonitoring` says, the reference's Auto Monitoring preference: `manual` never, `whileRecordEnabled` always, `whileRecording` only while the transport records, and `tapeMachine` (the default) while it stands or records but not while it only plays back, so a take sounds as recorded when it is played back. For external monitoring through a mixer, the reference's advice applies: `manual`, with every monitor button off. `transport.record` starts recording (starting playback if it stood) or punches in while it plays, `transport.record` with `record: false` punches out, and `transport.stop` ends both; `transport.get` reports `recording`.
- **Switching.** The audio thread decides per block, from the transport block's `playing` and `recording`, so monitoring follows the transport at the block where a start, stop or punch takes effect (`Monitoring` in `src/engine/audio/automation.h`). The track's channel strip passes the input on to the track player only while the track monitors; it glides in or out linearly over the block in which that changes, so switching doesn't click. A new track starts at its state without a glide. A new mode applies at once: the engine reads the setting after every command and builds a new graph when it changed.
- **Direct monitoring.** Drivers that can route an input to an output themselves (`DeviceInfo::canMonitorDirectly`:
  ASIO's input monitor, which the driver may support or not) monitor without the round trip through the engine.
  `canMonitorDirectly` in `audio.devices` and `audio.get` says which can, and `directMonitoring` in `audio.setDevice`
  turns it on (the reference's checkbox in the device's settings); a driver that can't refuses, and no device is open
  then. With it, an audio track that plays into an output bus doesn't get its input through the graph: while it
  monitors, by the same rules as above, its input bus's ports play on its output bus's ports in the device
  (`Device::monitorInput`), at the fader's level, and a mono input on a wider bus at the track's pan between the bus's
  first port and the one after it, as ASIO pairs them. Other inputs play on the port of the same channel. Automation
  doesn't reach the hardware. Each input port plays on one output, so the first monitoring track in track order that
  uses it wins. Tracks that play into a group are monitored through the graph, since the group isn't on the device, and
  so are tracks with mute automation that reads, which the device couldn't follow from its sample on, tracks whose input
  bus, or a parent bus, has inserts, whose effect the device couldn't add, and tracks whose input is an output bus or
  another channel, whose audio the graph feeds them: an output bus is no input bus and has no device inputs to route
  ([routing.md](routing.md)). The engine sets the routes again whenever the project or the mode changes and after every
  transport command, as the transport is requested (the device switches at once, not at the audio thread's next block),
  and when it takes over a punch in or out or a stop after punch out from the audio thread (`transport.update`, or the
  end of `audio.render`; [playback.md](playback.md)), and turns them off when it closes the device. The dummy device
  monitors directly by adding the inputs to what it outputs and captures, splitting a pan linearly.
  `tests/latency_tests.cpp` covers direct monitoring, its panning and its fallback to the graph, also for input busses
  with inserts and for a child whose parent bus has them.
- **The channel latency overview** (#119, reference manual pp. 498-499). `channel.latency` reads, for every channel of
  the project or those given (channels and busses alike), what adds latency on it and the total, in samples and in
  milliseconds: `sources` lists each insert slot with its plugin's name and the latency the plugin reports (a slot
  whose plugin isn't made yet, with no device open or inactive reports 0; a bypassed one still delays the audio, so it
  counts), then the channel strip's modules that add latency (the limiter's 1 ms look-ahead while it is on or an
  automation lane could turn it on), then the panner (GNUbase's panners add none yet). A bus's sources are its inserts
  and its strip's limiter in the same way. Each source has its `type`: `insert`, `strip` or `panner`. The slots'
  latencies come from the audio engine (`AudioEngine::slotLatency` through `PluginSlot::latency`), which also reports
  whether the plugin has a low-latency mode (`hasLowLatency`) and which of them latency constraining turned off (`off`)
  or switched to that mode (`lowLatency`). The mixer shows the overview in the Channel Latency section and dialog of
  audio channels and busses, marking each insert's latency (*) with a mode or (**) without, whether or not constraining
  is on (p. 499) ([mixer-window.md](mixer-window.md)).
- **Latency constraining** (#119, reference manual p. 994, Constrain Delay Compensation; the threshold is the Delay
  Compensation Threshold for Recording on p. 1622). While the user setting `audio.constrainLatency` is on, the insert
  slots of channels on a live path — instrument channels, record-enabled audio tracks, group and output channels;
  plugins on effect channels are disregarded, and so are an input bus's inserts, which process what tracks record from
  them — whose plugins report more latency than `audio.constrainLatencyThreshold` (in ms, 0 by default, so all of them)
  are constrained at the graph build (`AudioEngine::attachSlots`): a plugin with the `plugin::LowLatency` extension is switched to its low-latency mode
  (`SlotInstances::setLowLatency`), out of the graph while the job thread switches and activates it again, so its
  latency drops, and one without is turned off, its node left out of the graph so the audio passes the slot unchanged;
  a plugin already in its low-latency mode keeps playing, even if that still reports more than the threshold (p. 499:
  it gets the mode switched on, not turned off). The mode crosses to plugins in host processes too, where CLAP plugins
  opt in with GNUbase's own extension ([plugin-extensions.md](../plugin-extensions.md)). Turning the setting
  off or the channel leaving the live path switches the plugins back, from the instances' own state. A plugin that
  refuses to turn the mode on (its `set` returns false, or the call to its host process fails) is turned off like one
  without the mode, with `lowLatency` false, until constraining releases the slot. One that refuses to turn it off stays
  in the mode, keeps playing and is reported with `lowLatency` true. Either way the graph builds don't ask it again: it
  is asked the next time constraining applies to the slot or releases it. `channel.latency`
  reports the affected slots with `off` or `lowLatency`, and their latency as it now is. Constrain Delay Compensation
  limits what the graph's delay compensation does on the live path; turning it off again restores full compensation
  (p. 994). It is a toggle on the project window's toolbar (p. 57) and in the transport bar and panel (p. 306), in
  sections of their own that are hidden by default, and an item of the mixer's Functions menu (p. 462); all of them
  follow the setting. A VST3 plugin has the low-latency mode if its controller names a parameter for it
  (`IParameterFunctionName` with `kLowLatencyMode`): the adapter sets that parameter while the plugin is inactive and
  gives it a block without audio, so that it reports the mode's latency when it is activated again. Switched back, the
  parameter has the value from before, so a mode that the user turned on stays on. The plugin's state is saved with that
  value too: a project saved while latency is constrained opens with the mode as the user had it
  (`tests/pluginstates_tests.cpp`).
  `tests/channellatency_tests.cpp` covers the decision, the live-path channels and output busses, effect channels and
  input busses, and shows the latency test plugin's latency in its host process, also after it changed.
- **Delay compensation across the graph** (#71, reference manual p. 994). When the graph compiles, each node's path
  latency is the longest of its audio inputs' path latencies plus its own processor's. Every audio input whose path is
  shorter gets a delay line of the difference, sized then on the command thread, so all paths into the node line up and
  busses sum aligned inputs. Tracks (their source and slots too), sends, group, effect and output channels, busses and
  the listen bus are all nodes and are compensated alike, and so are plugin side-chain inputs (#74), each another audio
  input of its slot's or instrument's node ([plugin-slots.md](plugin-slots.md#side-chain-sources-74)). The main mix is
  late by its longest path, and everything in it keeps its relative timing. The same goes for the project's output
  busses that play on the device, the ones without a parent bus or parent channel: every one of them is late by the
  longest path into any of them, so a spare output bus, which has no plugin on its path, plays in step with the main mix
  instead of ahead of it, and so do the hardware outputs they play on. A child bus of an output bus, or of a group or
  effect channel, feeds its parent and keeps its own path latency, so what comes after it is not delayed twice; whatever
  follows an output bus (a track that records it) counts with the longer latency. An input bus's latency doesn't count
  in the path of the track it feeds: its own clips play in time, while the live input the bus brings is late by the
  bus's processing and can't arrive earlier; recordings of the bus compensate as before. `tests/latency_tests.cpp`
  checks two tracks with the same clip, one on an input bus with a limiter insert, against each other in playback and in
  an export. A track fed by a channel or an output bus plays its own clips through a separate delay line at the strip's
  input, so it can still monitor the feed independently and both arrive at the strip together. A track with a modulator
  that takes side-chain sources does the same, so its clips wait for the late side-chain and line up with the other
  tracks (#3224). An instrument with a late side-chain plays its own MIDI parts and instrument automation at the
  position of that input. Other tracks' MIDI outputs and sends play at that position too, including the pedals and other
  controls chased at a start or jump. The listen bus plays what the user listens to and keeps its own path latency. The
  sums stay in a fixed order, so the output is bit-identical for any number of processing threads. A graph built to
  replace a playing one takes over the delay lines of the input paths whose compensation stayed the same, so a routing
  change, a plugin inserted or removed, or a reported latency change elsewhere does not make those paths drop out
  (#2510). A line is matched by the node that receives and by what plays into it: a channel's output by the channel,
  whichever of its nodes is the last one, so post-fader inserts added, moved and removed on a delayed channel leave its
  line alone (#3063), and so do inserts above one whose main input waits for its side chain; a send by its number, an
  automated direct route by its slot, and a side-chain source by its place among its channel's. A channel or output bus
  counts as the same receiving node with and without inserts, although its first insert gives it a source node (#2911).
  The delay that keeps an output bus in step with a later one sits in front of its first node, less the latency of its
  own inserts and strip, so changing its inserts doesn't move it to another connection. What to take over is chosen on
  the audio thread at the swap: the new graph reads the state of the graph that actually played, following any graphs
  compiled in between that never processed a block, and continues its hold, crossfade and read position. A line whose
  compensation changed is shifted to the new length; a shorter line is also crossfaded out of the old one over at most a
  block, and a longer one keeps playing the old delayed signal for the whole growth before it crossfades. When a line's
  compensation drops to zero, its remaining samples crossfade into the undelayed input over at most a block instead of
  jumping forward. The line keeps taking the input during that crossfade, so compensation that comes back before its end
  finds it complete and plays delayed again at once. After the crossfade the line is gone: compensation that comes back
  later, like that of a path that had none, starts with an empty line, so the path is silent for its new delay and
  nothing from before plays (#3063). A length that changes again while a longer line still holds the old delay goes on
  from that old delay; one that changes during a crossfade ends the crossfade there. A line whose sender's channel count
  changes starts anew. The take-over happens on the audio thread, copying into storage allocated at compile, so nothing
  allocates, locks or blocks; storage it replaces is freed on the command thread with the graphs that used it. A plugin
  that reports a new latency asks for a restart as before: the engine builds the graph again off the audio thread and
  reads the new latency, which sizes the delay lines anew; tails are handled as they were. While `adjustRecordLatency`
  is on, a recording's path latency is taken into account: the record offset includes the main mix's path latency, and
  the graph feeds of tracks that record a channel or an output bus are read `path latency` frames earlier, as far as
  their path latency is below the record offset, so both device input and downmix recordings line up.
  `tests/delaycompensation_tests.cpp` covers the delay lines, the output busses lining up with each other, the render
  skipping and the rebuilds, also those from inserts added, moved and removed on an output bus while it plays. It also
  null-tests the clips of an internally fed track through a rebuild and a mixdown, a track with a modulator's late
  side-chain against the same project without the side-chain, and an instrument's note gate against its late side-chain
  input with the latency reporter. It checks the note timing and sustain chase from the instrument's own track, a routed
  MIDI track and a MIDI send. It also checks that rerouting a MIDI track releases notes its old instrument is still
  playing when their note-offs are waiting in the delay, and that notes held by another source keep playing. It checks
  that a stop clears the old routed notes when the late transport reaches the instrument and keeps notes delivered in
  the stopped block. `tests/latency_tests.cpp` and `tests/recording_tests.cpp` cover recording with the option on and
  off.
- **Automation behind latency** (#71). A channel's source node plays the automation for the whole channel, but the audio
  reaches what applies it later: the plugins in the lower slots, the strip's sections, the fader with the panner, the
  mute and the sends, and everything on a group, effect or output channel or a bus whose inputs are late. So each lane
  plays where the transport was as many frames ago as the audio is late there (`AutomationDelays`): the path latency up
  to the processor that takes the lane. `AudioEngine::delayAutomation` reads the delays from the compiled graph. The
  player looks the transport up in a history of its last starts, jumps and stops (`TransportHistory` in
  `src/engine/audio/transporthistory.h`), so the automation follows the late audio across cycle jumps, locates and stops
  too. Before the first block the transport counts as standing where that one begins. A value set by hand takes effect
  at the control's processor, and when a delay changes with the graph, the lane gets its value at the new position.
  While writing a fader lane, each manual move is saved at the project position of the audio then arriving at the fader.
  `tests/delaycompensation_tests.cpp` null-tests a mix with automated tracks, sends, plugins, group and effect channels
  with the latency reporter in front of them against the mix without it; `tests/automation_tests.cpp` compares late
  lanes with lanes in time across jumps and stops. It also checks that a fader released or punched out before its audio
  catches up keeps its old curve, and that VCA gains and automation still apply while a fader write waits.
- **Not compensated yet** (#71). Pan, mute, send controls, strip sections and plugin slot parameters are still written
  at the project cursor. Their lanes play at the position of the late audio, so the written moves play back later than
  they were heard.
- **Skipping path latency in renders** (#71, #760). A mixdown export, a quick or queue export, a project preview, a
  render in place, a freeze or an export from a point leaves the leading frames of its target path's latency out of its
  file, so the file's first frame is the range's start (or the project's start for a freeze or preview) and it lines up
  with the project timeline. The latency skipped is the graph's path latency to the target node (plugin slots, the
  strip's look-ahead, side-chain and plugin latency and the longest path into it); for a point it is the path latency up
  to that point: `source` before the pre section and slots, `inserts` after the slots before the strip's look-ahead,
  `strip` and `panner` after it. The render processes that many more frames and drops their output, writing just the
  range and tail frames, so parallel paths, plugin output and tails line up as they do in playback. A freeze file
  therefore plays at the same project positions as the unfrozen track, and freezing or rendering in place null-tests
  against the live render. A render from a point still starts from empty delay lines rather than taking over what played
  last, so its output doesn't depend on playback before it, and so does the graph of an export's own renderer once its
  plugins are ready. `tests/delaycompensation_tests.cpp` plays the same sine on
  two monitored tracks, one through a limiter whose look-ahead delays it, direct, through a group channel and through an
  effect channel's send, and checks at 1 and 8 threads that the main mix is the uncompensated mix delayed by the
  look-ahead: sample-aligned, and bit-identical across thread counts. It also puts the latency reporter test plugin in a
  slot on one of two parallel paths, checks that the slot's own reported latency reaches the compile, and changes it
  once to check that the rebuilt graph sizes its delay lines anew. It plays a limiter-compensated path while an
  unrelated track gets a send, so the graph is rebuilt during playback, and checks at 1 and 8 threads that the mix is
  the same as without the rebuild: no gap after the swap. It also adds, moves and removes bypassed post-fader inserts on
  a delayed track that plays by its output, a group channel, a send or a direct route, and finds no sample changed. The
  same file checks with the latency reporter that mixdown exports (main mix and individual channels), project previews,
  render point taps, render in place and freeze files are sample-aligned with the reference and with the unfrozen
  render. `tests/graph_tests.cpp` covers the delay lines across blocks, a delay shorter than a block, a node with one
  input, which gets none, a graph that replaces another and keeps the delay line of a path whose compensation stayed the
  same, shifts it or crossfades one whose compensation changed, and fades one whose compensation drops to zero out into
  the input. It brings compensation back during that fade and after it, and changes lengths again while a take-over
  still runs. It also compiles a graph from one that hasn't played a block yet, so the newest must take over the line
  from the graph that did play, and gives a channel's first send a destination, so the second send keeps its line.
  `tests/renderinplace_tests.cpp` exports after playback and checks that the render skips its path's latency and starts
  with fresh effects, not with what played last.
