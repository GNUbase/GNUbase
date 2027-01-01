# Automation

Automation lanes, their points and how they play (#120). The project window shows and edits them on automation
tracks ([automation-tracks.md](automation-tracks.md)), and the automation panel
([automation-panel.md](automation-panel.md)) opens from Project > Automation or F6 in the right zone or a window of
its own.

- **Automation** (#120) lives in lanes (`AutomationLane`): one per track and target, with a read flag and points. A
  target is the channel's `volume`, `pan` or the combined panner's `panLeft` and `panRight` ([mixer.md](mixer.md)), its
  `mute` button on tracks with audio channels and on MIDI tracks, an audio send level (`sendLevel`, in dB), On switch
  (`sendOn`, 0/1) or pre/post switch (`sendPreFader`, 0/1), each with `number` 1-16, a cue send's level
  (`cueSendLevel`, in dB, `number` the cue mix's slot 1-8, [control-room.md](control-room.md)), a direct routing
  destination switch
  (`directRoute`, 0/1, `number` the slot 1-8; [routing.md](routing.md)), a parameter of the track's built-in
  `instrument` (on a MIDI track, of the instrument it plays, below), a parameter of the built-in `plugin` in one of the
  channel's slots (`slot` and `parameter`, as `parameter.list` names them), a parameter of the channel `strip`'s
  sections on tracks with audio channels (`parameter`: the pre section, the equalizer, the gate, the compressor and the
  limiter, [channel-strip.md](channel-strip.md); input and output busses have these lanes too, owned by the bus instead
  of a track, #2339, and the plugins in a top-level bus's slots have `plugin` lanes owned by the bus as well (#3045);
  both show in the project window as a track's, [automation-tracks.md](automation-tracks.md)), a parameter of the
  `midiEffect` in one of the MIDI insert or send slots of MIDI and instrument tracks (`number`, 0 to 3 the inserts and 4
  to 7 the sends, and `parameter`, [midi-effects.md](midi-effects.md)), or a MIDI `controller` (number and channel),
  `pitchBend`, `channelPressure` or `polyPressure` (number: the pitch, and channel; #637, which the reference lacks) on
  MIDI and instrument tracks. A point has a position in its track's time base, a value in the target's unit (dB for
  volume, -1 to 1 for the pans, 0 or 1 for mute, the send switches and the direct routing switches, the parameter's
  range, 0 to 1 for MIDI) and the shape of the segment that starts at it: `step` holds the value, `linear` ramps to the
  next point, `curve` bends the ramp by `curve` (-1 to 1). As the reference manual describes (p. 870: ramp curves for
  continuous parameters, step curves for on/off ones), mute, sendOn, sendPreFader, directRoute and the stepped
  parameters of instruments, plugins, MIDI effects and the channel strip (its switches, cut slopes and EQ band types;
  `parameter.list`, where mute is a parameter too) have step curves: their points are always steps, with whole values or
  the values of the parameter's step count. A mute lane that plays overrides the mute button, which mutes again when the
  lane stops reading or has no points; solo works as before. A file's points of mute and stepped-parameter lanes (from
  builds before #621, other applications or changed by hand) load as steps with those values. A built-in plugin's lanes
  have the values set for its parameters as static values, and for parameters not set those of the plugin's state, so
  its state keeps the values it holds (the reference manual, p. 872: a parameter without automation keeps its value). A
  plugin's lanes go with it when it is removed or moves to another channel, and stay when it moves to another slot of
  its channel (the reference manual, p. 872), in the same undo step; a duplicated track's lanes automate the copies of
  its plugins. A plugin that isn't built in is automated once the engine has made it and it reported its parameters
  (plugin.parameters, #70), which `parameter.list` and the lanes then know; `plugin.insert` takes scanned effects of
  other formats too, and their plugins run in host processes, unlike built-in effects. Like the track's events, points
  are in ticks on musical tracks, so automation follows the tempo map, and in samples on linear ones, so it keeps its
  time when the tempo changes; switching the time base or the sample rate keeps their time. Points at one position play
  in the order they were added: the last one is the value from there on, which makes jumps. Before the first point a
  lane has the first point's value and after the last point the last one's, unless the project uses virgin territory; a
  terminator point ends the curve up to the next point ([virgin-territory.md](virgin-territory.md), #124). With
  `automation.set` `followsEvents` (a setting, off by default, not part of the project or undo) moving an audio event or
  a MIDI part moves the points in its range with it and replaces the points where it lands, in the same undo step; the
  toolbar's Automation Follows Events toggle and Edit > Automation Follows Events set it, as the Global Automation Mode
  menu sets `writeMode` ([automation-panel.md](automation-panel.md)). Both stay when GNUbase starts again: they are the
  user settings `editing.automationFollowsEvents` and `editing.automationWriteMode`, which `automation.set` saves and
  `settings.set` changes too (#2877). A write mode or toggle whose saving failed counts until GNUbase ends, and
  `settings.set` with the stored value changes nothing then: set it with `automation.set`; trim and the fill options
  start off. Besides `read`, a lane has `write`, `suspendRead` and `suspendWrite` (below, #122).

- **Plugin parameter rescans** (#70). When a plugin reports its parameters again through `HostParams::rescanParams`
  (values after a preset, texts, names, modules or flags, or a new list while inactive), the engine re-reads them on the
  plugin's main thread and the document follows through `plugin.parameters`, transiently and without an undo step. A
  lane keeps its points when the plugin renames its parameter or changes its range; a lane of a parameter the plugin no
  longer reports is orphaned and kept, playing nothing. A rescan takes the plugin's values for every parameter,
  including one set with `parameter.set`, which follow the plugin as its own changes do, and sends nothing back to the
  plugin. A parameter list change applies only while the plugin is inactive; a parameter a rescan adds can be automated
  afterwards. A list whose plugin instance was made again since, such as a rescan on its way when undo put the slot's
  earlier state back, is skipped.
- **A MIDI track's instrument lanes** (#639, which the reference lacks: there the instrument's own track or rack return
has them). A MIDI track routed to an instrument track or a rack return (`channel.set` `output`) has `instrument` lanes
for that instrument's parameters, which `automationLane.targets` lists under the instrument's name. They play on the
instrument's channel as the instrument track's own lanes do, whatever the MIDI track's MIDI channel; while the MIDI
track is silent (muted by its button, soloed out or disabled) they play nothing, so that it doesn't change the
instrument that other tracks play, and once it is heard they play again. A mute lane that plays overrides the mute
button, and gates them with its curve: in the range where the curve mutes the track they play nothing there, so the
instrument keeps its static value, or the next lane's value, and outside that range they play again (#2329). A lane of a
parameter that a lane of the instrument track plays too doesn't play, and of two MIDI tracks' lanes of one parameter the
older lane plays, except where its track's mute curve mutes it, where the younger lane takes over. Routed elsewhere, or
to a frozen instrument track, the lanes stay and play nothing, like those of an instrument that changed; routed back,
they play again. Copying and pasting them works as between instrument tracks: onto a track that plays the same
instrument.

## Writing

- **Write passes** (#122, reference manual pp. 870-872, 885-894) record parameter changes while playback runs. A lane's
  `write` flag (`automationLane.add` and `automationLane.set`, saved with the project) is its write enable: with it on,
  a change of the lane's parameter through `channel.set` (volume, pan, panLeft, panRight or mute) or `parameter.set`
  (any parameter of `parameter.list`: also those of the instrument, the plugins, the channel strip and the MIDI effects)
  while the transport plays is written as a point of the lane's write pass in the track's time base. A fader writes at
  the position of the audio arriving there after path latency (#71), and other controls normally use the project cursor.
  The points join that command's undo step. A plugin that changes a parameter itself in its editor sends it with
  `ParamGestureBegin`, `ParamValue` and `ParamGestureEnd` (docs/plugin-api.md); the engine writes each change at the
  sample the plugin processed it, and the gesture's end releases the lane, so in touch mode it punches the pass out at
  the end's sample (#70). The begin, changes and end of one gesture are one undo step, and so are those of gestures open
  at the same time. The engine takes the plugins' changes from the audio thread every few milliseconds, but posts the next
  `automation.takePluginChanges`, which applies them, only once the one before has begun, and so with its other periodic
  commands: however much a plugin sends while commands take long, Stop waits behind a few commands only (#3172), and it
  finds the changes that still wait, as they aren't in the queue. Of the waiting values of a
  parameter only the last is kept unless they write automation; no gesture is lost. A change the plugin marks `DontRecord`, such as a controller it mapped to a parameter or a value its
  processor reported, updates the document's value but writes no automation. A hosted instrument's changes write its
  track's `instrument` lanes (#3029). `channel.set`'s pre, eq and strip keys write the section parameters whose values
  they change, and those they name whose lanes play another value at the cursor, such as a switch set to off, which it
  is, while its lane plays on (#2873). With `released` they let go of the lanes of their sections' parameters. A track's
  `writeAutomation` (`track.set`, its W, saved with the project; pp. 870-871) makes every parameter of its channel write
  as a lane's `write` does, and a parameter without a lane gets one, reading, at its first write while playback runs (no
  volume lane in trim mode, which changes only existing curves); turning it on turns reading on for the track's existing
  lanes (p. 871) in the same undo step, passing it on to linked channels' lanes as `automationLane.set` does, and
  turning it off punches out the passes of the track's lanes that don't write themselves. The lane's own `write` stays
  as it was, so turning it off while the track writes punches nothing out. `automation.get`'s `writingLanes` lists the
  lanes a write pass of which runs now, which with `write` is the write status a W button shows: off, enabled, or
  writing; the event `automation.writing` announces the list whenever it or a delta changes, so that the track list's
  and mixer's W buttons follow it ([track-list.md](track-list.md), [mixer-window.md](mixer-window.md)). `writingDeltas`
  (in `automation.get` and the event) gives for each of those lanes how far the value its pass wrote last is from the
  one the lane's previous curve had there (in the target's unit; in trim mode from the previous curve with its trim
  curve), none for a lane that had no automation there: the delta indicator of the automation track while it writes (p.
  872, [automation-tracks.md](automation-tracks.md)). The pass starts where the control is first touched, replaces the
  lane's points from there on as it writes them ("if you draw over existing events, a new curve is created", p. 872),
  and brings back the points past its end. It ends at a punch out: the control released in touch mode (`channel.set` and
  `parameter.set` say the control was released with `released`, the mouse button up; in latch and cross-over mode a
  release doesn't end the pass, it only lets go of the control), `automation.punchOut` (Write clicked while automation
  is written), write turned off or the lane's `suspendWrite` set (`automationLane.set`), playback stopped (every
  transport command ends the running passes when it leaves the transport stopped), or in cross-over mode when a written
  value crosses the previous curve, which the pass's first write never does. `suspendRead` suspends the reading: the
  lane doesn't play while it is set, whatever `read` says.
- **Suspend Read and Suspend Write** (pp. 892-893): `automation.set`'s `suspendRead` and `suspendWrite` list parameter
  groups (`engine::automationGroup`) that don't play, or aren't written, on any track or bus, as the lanes' own flags
  do: `volume`, `pan` (with the panner's sides), `eq`, `dynamics` (the channel strip's gate, compressor and limiter),
  `sends`, `inserts` (plugins in insert slots), `mute` and `others` (the pre section, the direct routing switches,
  instruments, MIDI effects and MIDI controllers). A suspended group also stays out of lanes added later, so no write
  creates one, and suspending its writing punches its running passes out. The lists are the project's: saved with it, so
  that it renders the same everywhere, and no undo step.

- **The first pass** on a lane without points also gets the value from before its first write, as a step at the
  project's start: a lane plays its first point's value before that point too (initial values, p. 881), so the change
  would otherwise play from the start of the project instead of where it was made (p. 872, #2990). It is the lane's
  previous curve from then on, which touch returns to and cross-over crosses (`writingDeltas` has none in that pass).
  That goes for every parameter `channel.set`, `parameter.set`, `bus.set` and a plugin's own gestures write; not for
  controller input, whose value before isn't known, nor with virgin territory, where nothing plays before the first
  point.

- **What gets no lane**: a write adds only lanes that `automationLane.add` takes, so a VCA fader's mute, which isn't
  automated, writes nothing. `parameter.set` can name a hosted instrument's parameter as one of the plugin in the slot
  with the channel's id; it writes the parameter's instrument lane. Files from before #2954 may hold lanes their track
  lacks: loading leaves them out, each with a warning in `project.load`'s `warnings`, and keeps the rest.

- **The other punch outs** (p. 885): forward and rewind (`transport.locate` by seconds) and a locate while playing (to a
position or target) punch the running passes out where playback was, not where it went; so does a stop, also with return
to start. The cursor reaching the right locator in cycle mode punches a pass out at the right locator: the audio thread
counts the cycle's jumps (`transport.get`'s `laps`), a pass keeps the count of its last write, and its next write, punch
out or transport command that finds the count changed ends it at the right locator, in whatever lap the cursor is by
then; the engine doesn't wait for that write: when the cue thread sees the count change it posts `automation.syncLaps`,
which punches the passes out (blocking the lanes whose controls are held, as the write would) and announces it (#2461).
A jump of the arranger chain while playing is a transport jump the same way (p. 894 names the arranger functions next to
cycle mode): `arranger.goToStep` and `arranger.trigger` with the jump mode none apply at once and punch the running
passes out where playback was, and the chain's own turns that move playback are counted by the audio thread like the
cycle's laps (`transport.get`'s `arrangerJumps`, with `arrangerJumpFrom` where each turn jumped from), so the next
write, or `automation.syncLaps` when the cue thread sees it, that finds the count changed ends them there. A turn to
where playback already is (the next event directly follows, or the chain's end) counts none, and a step chosen with a
jump mode other than none waits for its jump point, where the turn punches the passes out, not at the click.
`transport.get`'s `locates` counts the locates the user or a command makes, also an arranger jump that applies at once,
which locates; the chain's own turns are no locates and don't make writes stale, because the pass keeps the turn in its
stamp and punches out where it jumped from (#2520, #2541). After such a punch out the lane writes nothing until the
control is released (`channel.set`'s or `parameter.set`'s `released`, or `automation.punchOut`) or playback stops, as
the Settings page's Continue Writing on Transport Jump describes (p. 894), but only while the control is held across the
jump: a pass records whether its control is held (every write holds it; a release in latch or cross-over mode lets go
without punching the pass out), and a jump blocks only a held pass, so a control released in one cycle lap and touched
again in the next, or released before a ruler click and touched again after it, writes there. With `automation.set`'s
`continueOnTransportJump` a locate or an arranger jump ends the pass where playback was keeping the last value, without
the fill options, and the lane writes on at the new position, so that every lap of a cycle or step of a chain can be a
pass of its own; forward and rewind still punch out. A plugin's parameter change or controller input queued just before
a locate is stamped with the transport's `locates` at that frame; if it reaches the automation writer after the count
moved on, it is dropped before it opens or extends a pass, so it can't erase the lane's points at its old position. A
gesture's end is never dropped: a stale end still releases the lane, as of now, where the locate ended the pass, not at
its old sample (#2541). With path latency, a fader pass keeps its last value through the jump's origin, and moves while
the old audio drains are heard without writing until audio from the target reaches the fader, where a new touch or a
continuing pass starts at the target with the fader's current value (#71). Releasing a touch or punching out while a
fader write waits cancels it and restores playback of the lane.

- **Letting go of a control** (#2873, pp. 885, 894). `automation.release` does what `released` does without sending a
  value: its `controls` name the controls as the parameters of `channel.set`, `bus.set` and `parameter.set` do. The UI
  sends it when a drag or a held arrow key ends and half a second after the last wheel turn, in the undo step of the
  gesture, and sends clicks, choices and typed values with `released` ([ui-engine-binding.md](ui-engine-binding.md)).
  `parameter.set`'s `held` false is for controls that can't tell when they are let go, such as the generic remote's
  ([generic-remote.md](generic-remote.md)): their pass ends at a jump without blocking the lane, and in touch mode it
  goes on until playback stops or jumps. With `automate` false it writes nothing, for the generic remote's Not Automated
  flag.

- **Write modes** (`automation.set`'s `writeMode`, a setting like `followsEvents`, default latch; reference manual pp.
  885-887) say how a pass ends at a punch out: touch returns the parameter to the previously set value (a point at the
  punch out with the previous curve's value there, or a terminator point where that is a gap, which is the static
  value); latch and cross-over keep the last value (a step point at the punch out). On/off switches (the mute, a
  send's On and pre/post, the direct routing destination switches and the on/off parameters of the strip, instruments
  and plugins) always latch, whatever the write mode (p. 887). The point returning to the previous curve has that
  curve's shape there, so a held step stays a step. With `returnTime` (seconds, p. 894) touch returns over that time:
  the released value at the punch out ramps to the previous curve's value that much later, where that curve has a value;
  the previous curve's points in between go. With virgin territory, a pass that ends inside a gap ends with a terminator
  point, so that automation data is found only where a pass wrote it (p. 881,
  [virgin-territory.md](virgin-territory.md)).

- **Reduction and spike detection** (`reductionLevel` and `spikeDetectionRange`, p. 894) clean up the points a pass
  wrote when it punches out (`src/engine/document/automationwrite.h`), keeping its first and last point. Spike
  detection removes a point that leaves both its neighbours' values in the same direction while they lie at most the
  range apart. Reduction removes, of a ramp, the points that a straight line between the points kept around them passes
  within a tolerance of (Douglas-Peucker): 0 % removes the points on that line, such as repeated values, and 100 % those
  within a thousandth of the parameter's range, about 0.15 dB of volume; of a step curve, the points that repeat the
  value before them.

- **Trim** (`automation.set`'s `trim`, a setting like `writeMode`, default off; reference manual p. 888) makes a write
  pass on a volume lane change the curve of a previous pass instead of replacing it ("trim allows you to modify the
  automation curve from a previous pass"). The pass keeps the curve it started with and writes the changes from it as a
  trim curve: where the control is moved, the change from the curve there; the lane plays the curve with the trim
  curve's values added (`trimmedCurve`, `src/engine/document/automationtrim.h`), so the curve keeps its shape and is
  raised or lowered as the cursor passes over it. At the punch out the trim ends per the write mode: touch returns to
  the trim curve the pass started with (0 without one), latch and cross-over keep the last change up to the punch out,
  and cross-over punches out where a written value crosses the curve as it played, trimmed by the trim curve the pass
  started with. The fill options spread the last change over their sections, except Fill Gaps, which has no effect in
  trim mode (p. 891). Trim changes only existing automation: where the lane has no points, or a gap, a pass in trim mode
  writes nothing, and a gap stays a gap. Wherever the trim curve holds one value, the curve keeps its points as they
  are, shifted by that value with their ids, shapes and bends: before the trim curve's first point and after its last
  one, and between two of its points whose segment holds one value (a step, or equal values at both ends), which with
  the fill options are the stretches outside the pass and inside the loop range; a bent segment the trim curve's points
  cut keeps its bend, scaled to the part on each side of the cut. Where the trim varies between its points, the curve is
  rebuilt there: bent segments become eight straight pieces.

  A track also has a trim mode of its own (`track.set`'s `trimAutomation`, saved with the project and part of the
  undo history; On Leaving Trim Mode freezes when trim mode is switched off "globally or individually for a track",
  p. 894): a track is in trim mode while it or `automation.set`'s `trim` is on, and a pass on its volume lanes then
  trims them.

  The lane keeps the trim curve apart from its points (`AutomationLane::trim`, `automationLane.list`'s `trim`, saved
  with the project) until it is frozen ("this renders all trim data into a single automation curve", p. 889): a pass in
  trim mode replaces the trim curve from its punch in, and the trim curve's points past its punch out come back, as a
  pass replaces a curve's points. `automationLane.set`'s `trim` replaces a volume lane's trim curve, which is how it is
  edited in stop mode (p. 888). The automation panel's Freeze Trim setting (`automation.set`'s `freezeTrim`, pp. 889,
  894) says when it freezes: `manually` (the default) with `automation.freezeTrim`, for a lane, the lanes of tracks
  (Freeze Trim Automation of Selected Tracks) or the whole project (Freeze All Trim Automation in Project); `onPassEnd`
  as a pass in trim mode writes, so the lane's points show the trimmed curve while it runs; and `onLeavingTrimMode` when
  a track leaves trim mode while a lane of it keeps a trim curve: `automation.set` switching trim off freezes the lanes
  of the tracks without a trim mode of their own, an undo step of its own, and `track.set` switching a track's
  `trimAutomation` off while trim is off freezes the track's lanes in the `track.set`'s undo step; with nothing to
  freeze, neither freeze changes the project. DAWproject's automation gets the curve as it plays, with the trim, and so
  does Combine Automation (`linkGroup.combineAutomation`), which leaves the lanes it rewrites without a trim curve. The
  trim curve's positions change with the points' when the track's time base or the project's sample rate changes, and a
  lower `maxVolume` limits its changes to the smaller range. With Trim on for the lane's track (`automation.set`'s
  `trim` or the track's `trimAutomation`) all editing affects the trim curve of a volume lane (p. 888):
  `automationPoint.add`, `automationPoint.set`, `automationPoint.remove`, `automationPoint.duplicate`,
  `automationPoint.copy` and `automationPoint.cut` take it instead of the points, as
  `automationLane.set`'s `trim` takes it (values are changes in dB, at most the whole range either way), and their
  `trim` parameter says it either way (`false` edits the points with Trim on, `true` the trim curve with it off). The
  automation tracks and the info line edit the trim curve too ([automation-tracks.md](automation-tracks.md)). Edits that
  cut or move a lane's points freeze its trim curve first, so that what they cut or move is the curve the lane plays,
  and the trim curve leaves the lane: Delete Automation in Range (`automation.delete` with a range, p. 889),
  `range.delete` (also without `time`, so `range.cut` too, Flatten Chain and what a range move cuts out), `range.move`
  without `copy` and `range.insertSilence` on the lanes of their tracks, automation following events that move points
  (`followsEvents`), and `track.import` at another position or with a range (the file's lanes). `automation.fillGaps`
  freezes it in the lanes that have a gap to fill, so that the gap plays the value it is filled with
  ([automation-panel.md](automation-panel.md)). A lane that froze is announced (`automationLane.changed`) even where the
  edit then finds nothing to change. Copying leaves the trim curve in the source lane and takes the curve it plays:
  `range.copy`, `range.cut`, `range.move` with `copy`, `automation.copy` and Flatten Chain keep the trim in what they
  paste, and a paste (`range.paste`, `automation.paste`) or move first freezes the trim curve of the lanes the
  automation lands in, with Trim on or off, so that it plays what was copied. While a lane keeps a trim curve, its
  automation track shows the points lighter (the lane's `.trimmed`) and the curve it plays, with the trim, darker over
  them (`curve.trimmed-curve`, p. 888). The automation panel's Automation Functions menu freezes the trim curves of
  every track, or of the selected ones ([automation-panel.md](automation-panel.md)), and a parameter's automation track
  menu has Freeze Trim for its lane ([automation-tracks.md](automation-tracks.md)). The track list's `trim` control (not
  in the default controls) and the mixer's Trim Automation button (shown with the user setting
  `mixer.showTrimAutomation`, off by default) switch a track's trim mode ([track-list.md](track-list.md),
  [mixer-window.md](mixer-window.md)). Trim works on a cue send's level lane as it does on the fader's, which a pass in
  trim mode changes instead of the lane's points ([control-room.md](control-room.md)).

- **Fill options** (`automation.set`'s fillToPunch, fillToStart, fillToEnd, fillLoop and fillGaps, settings, default
  false; pp. 890-891) write the last value the pass found across their sections at the punch out, overwriting what is
  there: from the punch out back to where the pass punched in, from the punch out to the start of the project, from the
  punch out to the end of the longest project (where the point at the punch out is the found value as a step too,
  whatever the write mode, so that no old point stands past it), between the left and right locators, or into every gap
  between the lane's points. An option is continuous unless it is one shot (`fillToPunchOnce`, `fillToStartOnce`,
  `fillToEndOnce`, `fillLoopOnce`, `fillGapsOnce`; pp. 891-892): then it is on for the next write pass only, and once
  no lane writes any more the engine turns it and its flag off and announces `automation.changed`. A jump of playback
  that leaves a held control's pass without fill options (Continue Writing on Transport Jump) doesn't use it up.

- **MIDI controller input** (#2502, reference manual pp. 1183-1185). The CC Automation Setup dialog (`ccAutomation.get`
  and `ccAutomation.set`) says where the controller data goes that a record-enabled MIDI or instrument track receives
  while it records and writes automation. `recordDestinationOnConflict` is `midiPart` (the default) or
  `automationTrack`, and `controllers` overrides the destination and the merge mode for one controller number,
  each listed only once: a repeated controller is refused.
  `globalMergeMode` and each controller's merge mode say how its part and automation track data combine on playback:
  Replace 1 - Part Range, Replace 2 - Last Value Continues, Average or Modulation, and for an individual setting also
  Use Global Settings. The settings are saved with the project and are no undo step. While the transport records and the
  track writes automation, the audio thread takes each controller event from the track's MIDI input and, when its
  destination is the automation track, queues it in a lock-free queue without allocating, with the position, the
  transport's cycle lap count, arranger turns and locate count (`transport.get`'s `locates`) playback had when it played
  it, so that the pass and the punch out that ends it count laps the same way also after the device reopens and input
  from before a locate is recognized when it arrives after it. Input from before an arranger chain turn isn't stale: its
  stamp places it where it played, and its pass punches out at the turn (#2520). The cue thread posts
  `automation.writeInput`, which writes the queued events as points of their controller's lane there, as a write pass
  does, one undo step per call; a call that writes nothing records no undo step and leaves the project unmodified.
  Controller input is no touch that stays held, since a MIDI controller has no release: a cycle lap or a transport jump
  ends the pass where playback was, and the input after it starts a new pass instead of blocking the lane. A transport
  stop or jump writes the queue out before it punches the passes out, and a change of the settings during a take moves
  the controllers after it, which the take's recording follows too. Controllers whose destination is the MIDI part are
  recorded there instead, not in both; input from before recording started, which the catch range takes, stays in the
  part, because the audio thread only queues controller input while the transport records
  ([midi-recording.md](midi-recording.md)); without writing or without recording the input records as before.

- **CC Automation Setup dialog** (MIDI > CC Automation Setup, `midi.ccAutomationSetup`,
  `resources/ui/cc-automation-setup.rml`, reference manual pp. 1183-1185, #2542). Its Lua reads the settings with
  `ccAutomation.get` and sends every change with `ccAutomation.set`, so the dialog applies at once and closes with
  Close: the global Record Destination on Conflict and Automation Merge Mode, and a table of individual controller
  settings, each a controller (CC 0 to CC 127), its record destination and its merge mode (Use Global Settings or one of
  the four modes). Add Individual Setting adds the first unused controller as MIDI Part and Use Global Settings, Remove
  Individual Setting removes the selected row, and choosing a controller that already has an individual setting is
  refused with a message. While it is open the dialog follows `ccAutomation.changed` and `project.reset`, so changes
  made elsewhere and a project that opens show in it, keeping the selected row while its controller is still there; it
  unsubscribes when it closes. Save As Default runs `ccAutomation.saveDefault`, which saves the project's current
  settings as the user setting `editing.defaultCcAutomation`; Load Default runs `ccAutomation.loadDefault`, which gives
  the project the default settings, or the factory settings while none was saved. Both are no undo step, and new empty
  projects (`project.new`) get the saved default while templates keep theirs. The setting refuses a `controllers` list
  that names a controller twice, and a stored default that doesn't parse anyway, e.g. edited by hand, leaves
  `project.new` the factory settings with a warning. The dialog's text is in the string table (`ccAutomation.*`).

## Playback

- **Automation** plays in each channel's `ChannelStrip` (`src/engine/audio/automation.h`), which wraps the channel's
processor (the sequencer, instrument channel or pass-through) and, on audio channels, a `ChannelFader` for volume, mute
and the panner. The command thread publishes the channel's lanes to the strip's `AutomationPlayer`, which turns them
into parameter events with sample offsets for every transport segment: a value at each point, a step exactly at its
sample, and a ramp as one event whose `ramp` field says over how many frames the value moves in a straight line. The
fader glides along it frame by frame, so a gain ramp has no zipper noise and is sample-accurate for any block size; so
does the channel strip's pre gain, which plays as a linear gain like volume and whose events go with the fader's to the
strip's sections (`StripSections`), which apply all their events at their samples
([channel-strip.md](channel-strip.md)). The fader glides along curves as straight pieces between points of a 64-sample
grid counted from the segment's first point. Mute fades out and in over 5 ms from the sample of its point on, so it
doesn't click. The mute button is the mute lane's static value, so it fades the same way, and a lane that starts or
stops reading while the button is on switches between the two in one change, without letting audio through. On a MIDI
track, which has no fader, the strip mutes the track's events from the sample of the mute's point: no notes, controllers
or other events go out while it is muted, from its parts or its MIDI input. The notes that sound end there with
note-offs, and then the pedals that hold notes and are down, at any value (sustain, CC 64; sostenuto, CC 66; hold 2, CC
69), go up, so no note hangs; in a full block both take the places of other events (`EventBuffer::addEnd`), whose values
wait for unmuting as if the mute had dropped them. The strip knows each pedal's value from the events that pass it and
from its track's own chase, which a routed MIDI track's sequencer gives its strip alone, while the instrument chases the
track by time with the others ([playback.md](playback.md)). Where the track's mute lane mutes at the landing position,
the instrument leaves the track out of its chase as one its mute button mutes, and the strip keeps its own chase for
unmuting. A mute lane or the button that unmutes lets new notes through and, at its sample, sends the latest value of
each controller, program, pitch bend and channel pressure that the mute dropped, per MIDI channel and in the order of
each kind's latest event, as a chase sends them by time (a bank select before the program change that came after it),
and sets the pedals that the mute released back to their values, also a continuous pedal's half pedal, so the instrument
ends up where the track's events left it (a pitch bend doesn't stay where it was), as a locate's chase would set it (the
reference manual, p. 1610, chases when positioning and when soloing). They go out after the values that the automation
sends again at that sample (`AutomationPlayer::play` gives the strip a copy of them): the channel's program, MIDI
volume, pan and MIDI automation that a start, a locate, a jump, new automation, a new processor or being heard again
sends, so the track's later values win over them, as where a mute lane unmutes, also for a kind whose chase setting is
off. A MIDI automation lane's new value at that sample (a step, the end of a ramp, a ramp's step, also a point at the
first sample of a block that sends the values again, a ramp's step there, or the value there that new points of the lane
in that block changed, `PlayedLane::replaced`) is the latest of its kind, as the track's own events are: it goes out
after what waits and replaces it; so does a program, MIDI volume or pan that a command sets in that block, and the MIDI
volume, pan and MIDI automation that a new program brings along, so that the program still goes first. One the command
sets in an earlier block while the mute button mutes the track (which sends nothing then) goes out as a value sent again
once it unmutes, so what the mute kept wins over it: the strip doesn't know which of the two came later. Dropping it
into the mute when it is set would let the later one win, but then a value set and set back while the track is muted,
e.g. by undo, would override what a part played after the value it went back to, which a value changed back while silent
keeps ([track-list.md](track-list.md)). The strip gets that copy only on a MIDI track (`ChannelStrip::playsMidiTrack`),
the only strip that reads it. The strip finds those values among what its source passes on at their sample, also when
the source leaves one out. What doesn't fit into the block next to the block's own events follows at the start of the
next block, after the values sent again there and unless an event of its kind came in between. A soloed-out or disabled
track sends none of it: the values wait until it is heard again, as the automation of the block says
(`AutomationPlayer::quietNow`): in the block in which the chase hears it too, also where a strip of the graph from
before still runs. Heard again after playback moved while it was muted or silent, it leaves the kinds its channel's
program, MIDI volume, pan and MIDI automation send to the chase that follows the channel's values, if the chase settings
chase that kind, and the kinds of its track's own chase in that block, and forgets what the mute kept of them before it
sends the rest, also a value that the track's MIDI input sent into the mute, as a jump does
([track-list.md](track-list.md)). A start, a locate or a cycle jump forgets them, found as the track's sequencer finds a
jump (`TransportJumps`): its chase sets what is in effect where playback lands. That includes the controllers that the
track's MIDI input sent into the mute (a modulation wheel moved while it was muted): they were played before
the jump, like the parts' values the mute kept, and the strip can't tell the two apart; no chase brings them back. A
mute at the jump's own sample, where playback lands in a muted stretch from an unmuted one, releases the pedals that
were down before the jump without keeping them for unmuting: the jump's chase sets the pedals that are down where it
lands. The strip keeps these values in `DroppedMidi`, fixed arrays in the channel's state, with a list through the kinds
that wait in the order of their latest events, so that a kind dropped again moves to its end in constant time, however
often kinds alternate. Channel ids start at 1 in every project, so a channel's state can reach the next project's track
with that id: the first strip of another project (`ChannelStrip::playsProject`, `RenderSnapshot::opened`) forgets what
the old track's mute kept and releases the pedals that are down at the block's start, before the new track's events, as
a mute does, as the next project may play the same instrument (`project.revert`); in a full block the block's last
values whose places the releases take wait for unmuting at their place among the block's events, so a later event of
their kind replaces them (a pedal's release after its press); the rest of the channel's MIDI state stays, so the notes
the old track let through still end with their note-offs or a mute. The muted track's own latest values win at its
unmute: if another track playing the same instrument changed one of these controllers meanwhile, unmuting sets the muted
track's value, where a chase would take the later of the two, and a kept bank select goes out without that track's later
program, so the instrument keeps that program and takes the bank with its next program change. It is kept as it is
(#1140): the reference manual chases when positioning and soloing (pp. 330-331, 1609-1610) and says nothing about what a
track sends when it is unmuted, and the strip knows only its own track's events. Direct monitoring can't follow
automation, so a track with mute automation is monitored through the graph instead
([latency-and-monitoring.md](latency-and-monitoring.md)). Processors that don't glide get the value of each grid point
at that point: instrument parameters and plugin parameters of formats without interpolated changes as parameter events,
MIDI effect parameters as parameter events that the track's sequencer hands to the effect in the slot at their sample
(`midi::g_effectEvents`), MIDI controller lanes as controller, pitch-bend, channel-pressure or poly-pressure events in
the channel's event stream, only where the value changes at MIDI 1.0's resolution (7 bits, 14 for pitch bend). A plugin
whose `Params::paramChangesInterpolated()` is true (VST3) gets the engine's breakpoints instead: the start and end of
each straight segment with their sample offsets, which the plugin interpolates linearly, and a point every 32 frames
(`plugin::g_minParameterSubBlock`) along curved segments; other plugin formats get sampled values, with curves broken
every 32 frames too. All of it renders the same for any block size, after cycle jumps and from any locate. A ramp's
steps and a curve's interior breakpoints fill at most half of a block's events, so notes keep their room; the start and
end of each segment and the hold points always arrive. A built-in plugin's static values reach it only through its
lanes, not also through `PluginSlot::setParameters` (`SlotInstances` leaves them out), so a static value can't arrive a
block before the automation that overrides it. On a channel with plugin slots the source node plays the automation and
keeps the plugins' events, keyed by the slot's index, in the channel's state; each slot node's `SlotStrip` adds its
slot's events to its plugin's events, since the source node always runs before the slots. Behind plugins with latency
the lanes play as late as the audio arrives ([latency-and-monitoring.md](latency-and-monitoring.md)). After a start, a
locate, a cycle jump or a change of the channel's processor or of a slot's plugin (e.g. a new instrument, or a plugin
that has become active) the player sends every lane's value at the new position at once; while stopped it sends the
values at the cursor when the cursor or the automation changes. A lane that doesn't read leaves its target at the
channel's static value. All of this allocates nothing on the audio thread.
- **CC Automation Merge Modes** (#2542, reference manual p. 1185) combine a controller's MIDI part data and its
  automation lane on playback. `compile` (rendersnapshot.cpp, `mergeControllerAutomation`) turns the two into the lane's
  curve before the snapshot is published, so the audio thread only plays the combined lane and stays allocation-free;
  the part's raw controller events are left out of the channel's controller stream. The per-controller mode is the CC
  Automation Setup setting, the global one unless the controller has its own. Replace 1 - Part Range plays the part's
  value inside the part ranges and the lane's value outside them, switching abruptly at the part borders; before a
  part's first controller event it keeps that first event's value. Replace 2 - Last Value Continues uses the lane until
  the part's first controller event, then the part's value, and after the part's end keeps its last value until the
  lane's next automation point. Average plays the mean of the part and lane values where both have data, and the one
  that has data elsewhere. Modulation scales the part's value by twice the lane's value and clamps it to 0 to 1, with a
  break where a scaled lane segment crosses the clamp and lane curves broken on their 64-sample grid into straight
  pieces; higher lane points emphasize the part curve and lower ones reduce it. A MIDI track routed to an instrument
  merges its own part and lane before its events reach the instrument; the instrument track's own parts and lane merge
  likewise. A controller's setting applies to every MIDI track that uses it.
- **MIDI mute decisions** (#1238, #1302). The values a mute keeps and sends when the track is heard again are described
  above, and these choices are deliberate. A kept bank select goes out before the track's own later program change; a
  program change of another track on that MIDI channel that came later isn't sent after it, so the instrument keeps that
  program and takes the kept bank with its next program change (#1238). A new program set in the block where the unmute
  happens takes the mark off the MIDI volume, the pan and every MIDI automation lane, so they go out after what the mute
  kept and win over the track's own values of their kinds, as on a track that isn't muted. A static value set in an
  earlier block while the mute button mutes the track goes out as a value sent again once it unmutes, so what the mute
  kept wins over it also when the track's event is the older of the two; a value set and set back while muted keeps the
  rule that it didn't change ([track-list.md](track-list.md), #1150, #1302).

- **What plays at the cursor** (#2874, pp. 871, 873; `src/engine/document/automationvalues.cpp`). `automation.values`
  lists the channels and busses whose lanes read, with the value that each target plays at the project cursor and, as
  `shown`, the channel's keys as `project.get` has them with those values in them. The values come from the curves of
  the newest render snapshot, so they are what plays: a frozen track lists only the lanes that play after its freeze
  file, such as volume, pan and mute, a MIDI track's instrument lanes show on the instrument's channel, but not those of
  a silent MIDI track, and a target in a gap isn't listed. `directRouting` in `shown` has each switch as its lane plays
  it, on its own whatever Summing Mode says, those without a lane static and those of slots without a destination off
  (#3018), also on an output bus with its hardware slots. Only a fader shows its own curve, without its VCA faders'
  (`RenderSnapshot::faders`). The event `automation.values` announces the list whenever it changed, after edits, undo,
  transport commands and settings that shape the curves (virgin territory, the controllers' merge modes), and while the
  device plays about 25 times a second: the cue thread posts `automation.syncValues` then, if any lane plays, so the
  audio thread does nothing for it. The project, its revision and its undo history stay as they are, and `parameter.get`
  keeps giving the static value. The mixer, the inspector, the track list, the insert slots' control panels and the
  panels of built-in instruments, and the quick controls in the inspector, the mixer and the instrument rack, show these
  values ([ui-engine-binding.md](ui-engine-binding.md)); a control being dragged keeps the mouse's value, and a drag
  starts from the value shown, from which linked channels count too (`from`, [link-groups.md](link-groups.md)).

## DAWproject

- In DAWproject, automation of volume, configured audio send levels, pan, mute and MIDI controllers (poly pressure as
the `polyPressure` expression with its `key`) is written as track-level `Points`: volume and send levels as linear
gains, pan normalized, curves as eight linear pieces, steps as `hold`, mute as `BoolPoint`s of the channel's `Mute`
parameter. Reading `project.xml` takes them back, mute's points as steps (also `RealPoint`s, rounded). The combined
panner's, the instruments', the plugins', the MIDI effects' and the channel strip's lanes stay in GNUbase's entry.
The CC Automation Setup settings are GNUbase-only data too and stay in that entry.

## Not yet

Nothing of the CC automation input (#2502, #2542) is left open.

- Not covered: an unrouted MIDI track heard again through the engine (#1302), because its output reaches no instrument
  and no device, so the engine can't observe it.

## Checks

- `tests/automationvalues_tests.cpp`: `automation.values` and its event after a locate, an edit, an undo, a change of
  virgin territory or a merge mode, suspended reading, in a gap, for a bus and a channel with a VCA fader, and the
  direct routing switches as their lanes play them, which the mixer and the channel settings follow (#3018), also an output bus's, without
  changing the project; `automation.release` in touch and latch mode, switches that latch in touch mode, and
  `parameter.set`'s `held`; linked channels counting from `from`; `channel.set` and `bus.set` writing a static value
  where the lane plays another one; and in the app a fader dragged in touch mode punches out on release, faders, wheel
  turns and mute clicks write again after a cycle lap, the wheel lets go with the mouse still on the fader, a linked
  channel moves as the dragged fader does, a click writes a strip's switch, and faders, panners, send levels, mute
  buttons and a bus's strip follow their lanes, as do the quick controls in the inspector, the mixer and the instrument
  rack, also for another track's parameter, which write and let go as well. The sampler's, the drum machine's and the
  insert slots' panels following theirs are in those panels' UI tests.
- `tests/automationwrite_tests.cpp`: among others, `quickControl.set` writing into the lane of its parameter, on the
  track or another one, its `released` in touch mode, and the quick controls' remote control writing.
- `tests/ccautomation_tests.cpp`: the CC Automation Setup settings' defaults, changes that are no undo step, the refusal
  of a global Use Global Settings, of a controller number out of range and of a controller listed twice, the refusal of
  a `editing.defaultCcAutomation` that lists a controller twice, the fallback to the factory settings when a stored
  default is invalid, their round trip through the project file, saving them as defaults, loading them into a project
  and new projects getting them, also after a restart; controller input that a record-enabled track receives while it
  records and writes automation going to the automation track or the MIDI part by the record destination, an individual
  controller's setting choosing for its controller only, and no lane when the track doesn't write; input kept across
  cycle laps and after a locate, a stop writing the queue before it punches out, input before the punch in left out, the
  catch range keeping input from before the start in the part, a mid-take destination change sending a controller to one
  place, a punch out after the device reopened keeping the stop's place, a call that writes nothing leaving the project
  unchanged, controller input queued before a locate and written after it leaving the lane's points at its old position
  alone, and the merge modes rendering part and lane data combined for each mode against golden WAV files (Replace 1,
  Replace 2, Average and Modulation, the last with a ramp lane).
- `tests/ccautomation_ui_tests.cpp`: the CC Automation Setup dialog opened from the MIDI menu, its global settings,
  adding, editing and removing individual controller settings, refusing a controller that already has an individual
  setting, Save As Default, Load Default, a new project getting the saved defaults, and the dialog following changes
  made elsewhere and a project that opens. `tests/localizeddialogs_ui_tests.cpp` audits the dialog in pseudo mode, with
  an individual setting added.
- `tests/automationwrite_tests.cpp`: a write-enabled track (`writeAutomation`) writing `channel.set`'s volume and a
  `parameter.set` into new lanes that read, only while playback runs, its write turned off punching them out, undo
  taking the lanes away, the flag saved with the project, enabling it turning its existing lanes to read (and linked
  tracks' lanes) in the same undo step, `automation.writing` announcing each change of the lanes that write;
  `channel.set`'s eq and strip keys writing only the section parameters they change, into write-enabled lanes or, on a
  write-enabled track, a new lane with a step for a switch, and `released` with the eq key punching out only the eq's
  lanes in touch mode, and the pre, eq and strip keys released on a track without their lanes keeping a held fader's
  pass; a first pass keeping the value from before it from the project's start, per write mode, with switches latching
  in touch mode, and none from position 0 or with virgin territory; a VCA track writing no mute lane, and its project
  loading as it was saved (`tests/dawproject_tests.cpp`: a file that holds such lanes loads without them;
  `tests/routing_tests.cpp`: a recorded mute, send switch and volume heard from where they were made); a lane removed
  while it writes (`automationLane.remove`, `track.remove`) taking its pass with it, and a project reset ending the
  announced passes.
- `tests/automation_tests.cpp` also checks that a fader's move and touch release land at the delayed audio's position,
  and that behind a latency plugin a locate or cycle jump keeps the previous pass's end and defers the next pass to the
  target, with and without Continue Writing on Transport Jump and with a control touched while the old audio drains. It
  checks that releasing or punching out a waiting touch preserves the curve and restores its playback, and that static
  and automated VCA volume still apply while the fader plays the live value.
- `tests/automation_tests.cpp`: write passes through the engine API with the dummy device running: gestures per write
  mode (touch returns to the previously set value at the punch out, as a step where the previous curve holds a step,
  latch keeps the last value, cross-over punches out where a written value crosses the previous curve, though never at
  the pass's first write, and a mute lane always latches whatever the mode), a lane without write recording nothing,
  turning write off or suspending the writing punching a running pass out, stopping playback punching it out, a pass
  that ends in a gap ending with a terminator point with virgin territory, the fill options to punch, to start, to end
  (overwriting the old curve from the punch out to the project end, in latch and in touch mode), loop and gaps, a
  suspended lane not reading, and the lane's flags round-tripping through the project file; a locate punching out where
  playback was and the lane writing again only after the release, which `channel.set`'s and `parameter.set`'s `released`
  sends: in latch and cross-over mode it lifts the block without punching a running pass out, in touch mode it is the
  punch out, and a control released before the jump — in one cycle lap, or before a ruler click — lets the next
  touch write, in latch and in cross-over mode; an arranger jump while playing (`arranger.goToStep` and the chain's own
  turn) is a transport jump like a locate: with `continueOnTransportJump` off the pass punches out where playback was
  and a held control is blocked until its release, with it on the pass ends keeping the last value and writing goes on
  at the new position; a chain turn that doesn't move playback (the next event directly follows, or the chain's end) is
  no jump and the pass keeps writing across it, and a step chosen with a jump mode other than none punches the pass out
  at the jump point, not at the click; with `continueOnTransportJump` writing on at the new position after a locate,
  rewind punching out per the write mode, the right locator in cycle mode punching out there with and without it, touch
  returning over the return time, and punching out leaving out a repeated point; `parameter.set` writing a channel strip
  parameter and the volume; `removeSpikes` and `reducePoints` on their own. - - `tests/automationtrim_tests.cpp`: write
  passes in trim mode with the dummy device running: in latch mode a ramp keeps its shape, moved by the change from the
  write to the punch out and itself again after it, touch returns to the curve at the punch out, cross-over punches out
  where the change crosses the curve, Fill to Start trims the curve from the project start, the curve outside the pass
  keeps its points (a bent segment before the punch in, a linear last point after the punch out), Fill Loop with the
  right locator inside the pass keeps the trim up to the punch out, with the locators before the punch in or after it
  the curve between the pass and the loop range keeps its points as they are (a bent segment there keeps its shape, bend
  and id), Fill Gaps has no effect, a pan lane writes as usual, and a lane without points gets none; `trimmedCurve` adds
  a trim curve's steps to a ramp with jumps where they are, keeps gaps and terminators, cuts a bent segment into eight
  pieces where the trim varies, keeps the points with their ids and the bends of the segments it cuts wherever the trim
  holds one value between its points (both points of a jump at one position, and no point where a merged stretch has
  none), trims nothing outside the curve with virgin territory and clamps to the range; with Freeze Trim set to manually
  a pass writes the trim curve apart from the points, which `automation.freezeTrim` merges in one undo step,
  onLeavingTrimMode freezes it when trim is switched off, and a pass over a trim curve replaces it from its punch in and
  brings its points past the punch out back; `automationLane.set` edits a volume lane's trim curve, refuses one on a pan
  lane or out of range, and the trim curve is saved with the project; a lane plays its points with the trim curve added;
  a track's own trim mode trims its pass with trim off, and switching it off freezes its lanes with onLeavingTrimMode,
  undone with the `track.set`; switching trim off leaves the trim curves of a track with a trim mode of its own, and a
  track leaving its own trim mode while trim is on freezes nothing; `trimAutomation` is saved with the project and
  refused on tracks without a channel. The track list's and mixer's trim switches are checked in
  `tests/tracklist_tests.cpp` and `tests/mixerwindow_tests.cpp`. `tests/automationtrim_tests.cpp` also checks that
  automationPoint.add, set and remove edit the trim curve while Trim is on for a track or for all, with `trim` either
  way, on volume lanes only and within the range, and that Delete Automation in Range, Delete Time, Insert Silence,
  automation following a moved part and a track import at the cursor or with a range freeze the trim curve first,
  leaving other tracks' lanes alone, and that Fill Gaps freezes it in the lanes it fills only. `range.move` within a
  track and `range.cut` with `range.paste` keep the values the lane played, `automation.copy` with `automation.paste`
  too, on the same lane and onto one with a trim curve of its own, and a freeze is announced where the edit changes
  nothing else. `tests/automationwrite_tests.cpp` checks `writingDeltas` (the deviation from the previous curve, in trim
  mode and without automation) and that `automation.syncLaps` ends a pass after a cycle lap and after the chain's own
  arranger turn without a next write; `tests/automation_tests.cpp` that a live cycle ends it by itself.

- `tests/automation_tests.cpp`: mute lanes as step curves that override the button; switching between the button and
mute automation lets no audio through at block sizes 64 and 512, and the channel is heard afterwards; a MIDI track's
mute ends notes and releases pedals in a full block, and a value whose place its end takes goes out when it unmutes;
what unmuting sends comes in the order of the latest events, also of kinds that alternate more often than there are
kinds, a bank select before a later program change, after the channel's values, also where the source leaves one out, a
pedal at its value, and what doesn't fit follows in the next block, before a controller lane's new value there; a track
heard again after a move forgets what its mute kept of the kinds chased for it, also of a soloed-out track's whole chase
and of what an unrouted track's sequencer chases into its events, but not of the channel's values it doesn't chase, and
another project's track on the channel gets nothing of the old one's and the old one's pedals go up first, also in a
full block, whose last values wait; a jump while only its button mutes it after a soloed-out move is chased as muted,
not soloed out; the values sent again fill the block with what the mute kept after the track's own event, a pedal's
release in a full block displaces a value, a pedal press and a value that unmuting sent in the same block, which wait
for unmuting, and a mute at the start of a block keeps what still waits; a lane's point at the first sample of a block
that sends the values again, a ramp's step, also at the first sample of such a block, new points that change a lane's
value there (and not those that don't), and a MIDI volume or program set in the block where a mute lane unmutes go out
after what the mute kept, a new program before the MIDI volume and the MIDI automation lane it brings along, and so does
a MIDI volume set with unmuting while the transport stands; a mute where playback jumps into a muted stretch, or a
locate into it while the transport stands, releases the pedals without keeping them; new points of a MIDI lane that the
channel didn't have before go out after what the mute kept; another project's full block that presses and releases a
pedal doesn't press it later; `DroppedMidi`'s list keeps its order through forgetting, dropping again, a send that stops
halfway and clearing; files' ramps on mute and stepped lanes load as steps; a built-in plugin's state values stay across
play, locate and cycle jumps. `tests/pluginparameters_tests.cpp`: a plugin's own gesture over its parameter writes a
point at the sample it processed the change, in a lane that has a curve before it, and playback sends the written value
at that sample, while a queued change from before a locate is dropped and doesn't erase points at its old position, and
a gesture's end queued before a locate still releases the lane when it arrives after it, as of now, so the next move
writes and with Continue Writing on Transport Jump on the curve past the locate comes back; in touch mode its end
punches out at the end's sample, not at the render's end, and at the right locator when a cycle lap came between; a
change queued before a stop is judged by its own stamp and still written, and it ends its pass where it played, so later
playback keeps the points after it; the engine doesn't send a plugin back the value it reported, and a re-posted list
keeps that value; a change to a read-only or unlisted parameter is skipped, and a removed slot doesn't drop the rest of
a `plugin.parameters` batch; a drain applies a plugin's changes in the order they happened, concurrent gestures join one
undo step, and a stepped parameter with fractional steps keeps them in `parameter.set` and in a gesture's write; a
plugin's reported parameters appear in `parameter.list` and a lane's points reach the plugin at their samples; a
plugin's reported parameters use its own `paramValueToText` and `paramTextToValue` for `parameter.list`,
`parameter.get`, `parameter.set` and quick controls, carry their module path in `module` and as
`automationLane.targets`' group (else the plugin's name) and their unit in `unit`, and round text input by their step
count, in the engine and through a host process; a plugin's `rescanParams` updates its names, texts and values
transiently, takes the plugin's value for a parameter set with `parameter.set` without sending anything back, and adds a
parameter while inactive, in process and through a host process; a failed slot's parameters use generic texts without
asking its plugin, and a hung host's unanswered query stops the rest of a command's queries; the parameter stress
plugin's gestures through a plugin host process arrive as `ParameterChange` records with their sample offsets and one
gesture id per begin, change and end.
`tests/pluginhost_tests.cpp`: a remote plugin's `rescanParams` reaches the engine host with the Info and Values flags
after the proxy has read the changed parameter info and values.
`tests/plugin_api_tests.cpp`: a built-in plugin's state values and the values set are clamped, stepped ones rounded, and
NaN, infinite ones and unknown ids skipped. - `tests/sequencing_tests.cpp`: a MIDI track's mute lane ends its sounding
notes at the point's sample and silences new ones, with and without the button; its mute releases the pedals that hold
notes there; unmuting, by the lane or the button, sends the latest controllers, program and pitch bend that the mute
dropped from the track's parts and its MIDI input, and a controller lane's new value where a mute lane unmutes after
them, at block sizes 64, 100 and 333 and from a start inside the mute; a locate while the button mutes the track chases
into the mute; a project loaded in place of another gets nothing of what the old project's MIDI track kept, and the
pedal it held down goes up; a track heard again after playback stopped while it was muted sends what its mute kept after
the channel's values, and forgets a value its MIDI input sent into the mute of a kind the chase sends; a stop where
playback ended sends nothing again, a cycle jump or a start forgets what the mute dropped before it, a track heard again
when another track's solo ends or enabled after playback moved or ran is chased, a track muted and disabled or soloed
out at a move is chased once, a note another track's mute button kept ends when a MIDI track leaves its instrument, a
track its button unmutes in a locate's or a cycle jump's block gets the jump's chase once, a track muted by its button
or a mute lane where playback lands is left out of the instrument's chase and its strip sends its own chase when heard
again, a mute lane at the landing position leaves the instrument track's chase alone and keeps its own track's values
for unmuting, also after a cycle jump, a button-muted track that gets a mute lane is left out of the chase where the
lane mutes, and a chase into a track's strip that doesn't fit goes on in the next block. A poly pressure lane sends its
pitch's pressure on the track's MIDI channel; `tests/automation_tests.cpp` checks its targets and saves and loads it. -
`tests/automation_tests.cpp`: a MIDI track routed to an instrument lists, adds, saves and plays lanes of the
instrument's parameters, and has none while routed nowhere; `tests/automationtracks_tests.cpp`: its parameter selector
follows a new instrument on the instrument track. The same file checks that a track's instrument lanes play while it is
heard and routed, the instrument track's own lane before them and the older of two MIDI tracks' lanes, that a muted,
soloed-out or disabled one plays nothing, and that a mute lane gates them where it mutes: there the instrument keeps its
static value, or the younger track's lane's value, and outside the range the lane plays (#2329). -
`tests/monitoring_tests.cpp`: a directly monitored track with mute automation that mutes is silent. -
`tests/dawproject_tests.cpp`: poly pressure lanes round-trip through `project.xml`; mute lanes round-trip through the
project file and as `BoolPoint`s through `project.xml`; plugin lanes stay out of it and come back from GNUbase's entry.

`tests/pluginautomationnull_tests.cpp`: the VST3 adapters report `Params::paramChangesInterpolated` and CLAP adapters
don't; a linear automation segment from -12 dB to 0 dB rendered through the VST3 gain test plugin as breakpoints with
linear interpolation follows the exact gain at every sample, and the same segment rendered through the CLAP gain test
plugin with sampled values nulls with it within the sampled grid's tolerance; many curved lanes in one interpolating
slot stop adding their 32-frame interior breakpoints once half of the event buffer is full. `tests/automation_tests.cpp`
also checks that a change a plugin marks `DontRecord` updates the document's value without writing automation, and
`tests/pluginslots_tests.cpp` checks that the flag reaches the engine's change queue.
