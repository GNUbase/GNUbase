# Control room and cue mixes

Control room monitoring (#191, reference manual pp. 520–532): what the engineer hears on the monitors and the phones
and the performers on the cue channels, on ports of their own and without touching the mix. Its cue mixes (#1865) are up
to eight, twice the reference's four (p. 522), with a send from every audio channel, hardware outputs of their own,
project persistence, and the mixer's Cue Sends section.

## The control room in the engine

`ControlRoom` (`src/engine/audio/controlroom.h`) keeps it in the user setting `audio.controlRoom`: it belongs to the
studio, not to a project, and is no undo step. Only the cue mixes are the project's.

- **Channels** (`controlRoom.addChannel`, `controlRoom.setChannel`, `controlRoom.removeChannel`, pp. 520–522). Up to 4
  `monitor`s and 6 `external` inputs in any format, one stereo `phones` and one mono `talkback`, each with a `name`, a
  `format`, its device `ports` by name (none: silent), an input `gain` from -24 to 24 dB and `phase`, which inverts it
  (pp. 529–530). They are addressed by type and number; removing one moves the later ones up, with what plays them. A
  port belongs to one channel: setting it takes it from the others, except that monitors can share theirs (p. 521),
  unless the user setting `audio.controlRoomExclusiveMonitorPorts` is on, which makes monitor ports exclusive too.
- **A track's input from the control room** (p. 522, `channel.set`'s `controlRoomInput`). An audio track records and
  monitors one of the external inputs or the talkback instead of an input bus when `controlRoomInput` names it: an
  object with the `type`, `external` or `talkback`, and the `number`, 1 to 6 for an external input and 1 for the
  talkback, or null for none, which leaves `input`'s. Setting an input clears it, and it clears the input. The track's
  input node reads that channel's device ports, so no bus needs them (p. 522), and the channel's `gain` and `phase`
  apply to what it plays before the take: the take is the signal after them and before any insert, so no plug-in
  delays it. A change of them glides over a block without a new graph. Recording, monitoring and direct monitoring go
  the ways an input bus's do. The project saves the type and the number. A computer without the channel, or with the
  control room's channel gone, plays silence and keeps the choice, which plays again when the channel comes back.
- **What they play** (`controlRoom.set` for the control room channel, `controlRoom.setChannel` for the phones and, with
  the type `cue` and the slot as its number, the cue channels, pp. 524–528). Each has `on`, a `level` and a `source`:
  `mix` (the main mix), `cue1` to `cue8` or `external1` to `external6`. A cue channel plays its own cue mix by default.
  The control room channel also has `dim`, which turns it down by `dimLevel`, `reference` with `referenceLevel`
  (p. 527), and the `monitor` it plays on, one at a time. While `reference` is on, the level is the reference level:
  a change of `referenceLevel` moves it, and a `level` of its own switches the reference level off and stays. It is
  the user's, so it survives a restart, and dim applies on top of it.
- **Speaker solos** (pp. 524–525, 834). The control room channel's main mix input has `soloLeftRight`, `soloFront`,
  `soloSurround`, `soloLfe`, `soloCenter` and `soloSurroundFront` (`controlRoom.set`). The four solo groups mute every
  speaker but the soloed ones, and add up; `soloSurroundFront` solos the surround channels too. `soloCenter` puts all
  soloed speakers on the center channel, or on left and right at -3.01 dB each when the format has no center (a mono
  format keeps its speaker); `soloSurroundFront` folds the surround channels onto the front speaker on their side at
  -6.02 dB, the surround center onto both at a further -3.01 dB. They act on the control room channel's main mix
  input, so the monitors hear them: the main mix on its own ports, and the phones and cue channels playing `mix`, stay
  as they are. They last for the session only, as talk does, and solos whose speakers the main mix does not have are
  left out. A change of them reaches the audio thread through the levels buffer and fades the whole solo matrix from the
  last block's to this one's, without a new graph.
- **Downmix presets** (pp. 525–528, 834–835). Each monitor keeps downmix presets of its own, saved with the user
  settings, in `downmixPresets`, and `downmixPreset` says which of them plays. A preset has a `format`, the output
  configuration the main mix is converted to (the monitor's `format` by default and while it is not set),
  `centerLevel`, `lfeLevel`, `surroundLevel`, `sideLevel` and `topLevel` in dB on the center, LFE, surround, side and
  top channels of the main mix, `gain` over all of them, and the low-pass and the encoding below. A monitor keeps at
  least one preset: `controlRoom.addDownmixPreset` adds one after the others, at 0 dB in the monitor's own
  configuration, and selects it, and `controlRoom.removeDownmixPreset` removes one and refuses the last, the preset
  selected staying selected, the next one if it is the one removed, or the last. `controlRoom.setChannel` `downmix`
  changes the levels, the switches and the format of the selected preset, and its `downmixPreset` selects another. A
  setting saved before a monitor kept several has its `downmix` as the first preset. The monitor keeps its own
  `format` and `ports`: the main mix is converted to the selected preset's format and then that to the monitor's
  format, both with `conversionGains`, so speakers of the same name stay as they are and the others fold as on the
  busses. The conversion is plain gains in the routing; the levels reach the audio thread through the levels buffer
  and scale the source speakers while mixing, gliding over a block, so a drag builds no graph. A change of the
  selected preset's `format`, of the preset selected, of the monitor's format while no preset has one, or of the
  switches below, builds the graph again.
- **The LFE low-pass and the Lt/Rt encoding of a downmix preset** (p. 835). `lfeLowPass`, off by default, low-passes the
  main mix's LFE channel at 120 Hz on its way into the monitor, a second-order Butterworth section, so that an LFE
  channel of a film mix stays in its band. `ltRt`, off by default, encodes the surround channels of a 5.1 main mix when
  the preset's output configuration is stereo as Lt/Rt, a matrix encoding: each surround channel plays in both
  outputs, the left one negative in the left output and positive in the right one, the right one the other way
  around, `left = L + 0.707 C - a Ls - b Rs` and `right = R + 0.707 C + b Ls + a Rs`, with a = sqrt(19/25) and
  b = sqrt(6/25). A decoder finds them again by what lies in both with opposite signs; a surround channel that
  reached one output alone would come out as a front one. The encoding's own gains are 1 and b / a, the second -5.01
  dB, and the surround level scales them: switching the encoding on sets the preset's `surroundLevel` to -1.2 dB,
  which is a, as the reference manual describes, and the user changes it afterwards. `ltRtPhaseShift`, off by default,
  turns the surround channels by 90 degrees from the front ones before they are encoded, which the reference manual
  asks for with it: two branches of first-order all passes, whose corners interleave from 70 Hz to 13 kHz, keep that
  turn within ten degrees of 90 between 150 Hz and 6 kHz, with the front channels through one branch and the surround
  channels through the other, so no latency is added and nothing waits for a delay line. Both switches keep their
  settings in a main mix of another format and in another output configuration, and act again as soon as the preset
  downmixes 5.1 to stereo. The control room keeps the states of a monitor's low-pass and of the phase shift's branches
  beside its levels, so that a graph that a change builds during playback (a track or an insert added) goes on with
  them instead of cutting those channels to zero for a moment, a click in the monitors; they start over only when the
  filters, the main mix's format or the sample rate change.
- **Listen.** With `listen`, the control room channel (by default) or the phones play the listening channels, and
  auditioned clips, at `audio.listenLevel` and turn the main mix down to `audio.listenDim`
  ([solo-mute-listen.md](solo-mute-listen.md)). `listenMode` says where the listen bus taps a listening channel:
  `afl` (the default) after its fader and pan, `pfl` before them, on its pre-fader tap, as a pre-fader send does
  (p. 528); `pfl` only while the control room is enabled, as disabled everything plays as if there were none. A
  change of it builds the graph again.
- **The metronome click** (pp. 524, 526-528). The control room channel, the phones and each cue channel have `click`,
  with `clickLevel` in dB and `clickPan` from -1 to 1: while it is on, they add the metronome's click to what they play,
  read from the graph's click bus (a node of its own, lined up with the device's output busses, so with latency in the
  project the click is as late as the mix the performers play to), mono, panned on a stereo output with the project's
  pan law and centered on wider ones, its level and pan gains gliding over a block, so switching them doesn't click.
  It sounds whenever the metronome does.
- **Meters** (pp. 524, 526-527). While the control room is enabled, `meter.get` has a `controlRoom` member: `channel`
  is the signal meter of the control room channel (what it plays, in the main mix's format), and `sources` lists each
  of its sources by name (`mix`, `cue1` to `cue8`, `external1` to `external6`) with its signal indicator, the peak of
  the last 100 ms in dBFS, null for silence. `meter.reset` with `"controlRoom"` starts them over, and while the device
  runs the engine announces changed readings as `controlRoom.meters`, at most every 100 ms. The Control Room
  window's meter shows the loudest channel.
- **Talkback** (`talk`, pp. 522, 528). While it is on, the talkback channel plays on the cue channels that have
  `talkback`, at their `talkbackLevel`, and the control room channel and the phones are turned down by `talkDim`, with
  `dimCues` the cue channels too. `autoDisableTalkback` silences it during recording, or during playback and recording.
  It is off whenever GNUbase starts. In the Control Room window the Talk button latches it on a click (also Enter
  or Space on the focused button, and letting go beside the button still ends the press) and is momentary when held
  for the user setting `ui.talkHold` seconds or longer, measured in fractions of a second (p. 528).
- **Enabled**, with at least one monitor, the control room takes the monitoring over: the main mix keeps playing on its
  own ports as it is, without the listen dim, and its meter shows the mix itself. A port that a monitor or the phones
  use plays only them, also when a bus has it, so a main mix on outputs 1 and 2 makes room for a monitor there. Without
  a monitor the main mix stays the monitoring bus, and its meter still shows the mix itself when the phones have its
  ports. Disabled, everything plays as if there were no control room, and its settings stay.
- **Presets of its channels** (pp. 40, 521, 528-530). `controlRoom.presets` lists the user's own, from the user setting
  `audio.controlRoomPresets`, and `controlRoom.savePreset` stores the current channels under a name, replacing one of
  the same name; `controlRoom.applyPreset` puts a preset back, and `controlRoom.removePreset` removes one. A preset is
  the monitors, phones, external inputs and talkbacks with their names, formats, device ports, input gain and phase and
  a monitor's downmix presets, and the state of Exclusive Device Ports for Monitor Channels, which applying it writes
  back (p. 521). Applying one lays each of the preset's channels over the one the control room has in its place, so
  that what the preset leaves out stays: what a channel plays, its level and its switches, which are the Main tab's,
  and the cue mixes, which are the project's. A phones channel listening at -30 dB keeps its level, its source and its
  switch when another studio's preset arrives. As the control room is no part of a project, none of this is an undo
  step either, and a preset survives a restart; once the channels have insert slots, a preset keeps those too.
- **Rendering.** `ControlRoom::process` runs on the audio thread after the graph: it reads the main mix's and the cue
  mixes' nodes and the device's inputs and adds what the channels play to the device's outputs, converted between
  formats as busses are ([channel-formats.md](channel-formats.md)). Channels, formats, ports and the downmix formats
  are in `ControlRoomRouting`, built with the graph; levels, downmix levels, sources, switches and the speaker solos
  reach the audio thread through a triple buffer without a new graph and glide over a block, so switching a source, a
  monitor or a solo crossfades. Levels that come with a change of the channels, their formats or their ports wait for
  the graph built from it, by a number that both have. A mixdown never has it.
- **Commands** return the control room, as `controlRoom.get` does, and announce it as `controlRoom.changed`. `save`
  false changes what is heard without writing the user settings, for the steps of a drag. `audio.ports` lists the
  enabled control room's channels at the ports they use (`controlRoom`).

## Cue mixes in the engine

- **Cue mixes** (`cue.add`, `cue.set`, `cue.remove`, pp. 522, 524). A project has up to eight cue mixes, each in a
  slot from 1 to 8, with an `id`, a `name`, a `format` and `ports` as an output bus has them. `cue.add` takes the first
  free slot and names it after the slot ("Cue 1", "Cue 2" and so on) without a name; a ninth is refused. `cue.set`
  changes a cue mix's name, format or ports by slot, keeping its ports only if their count matches the new channel
  count and clearing them otherwise; `cue.remove` removes it and clears its sends. A cue mix has no automatic ports:
  its ports are given by name, and without them its output is silent. Ports the device doesn't have stay silent and
  keep their names, as a bus's do.
- **Ports** (p. 132). `audio.ports` lists each cue mix's ports on this device (`cueMixes`), the cue mixes that use each
  output port, and the missing ports of cue mixes with those of the busses: an entry of `missing` has the `busses` and
  the `cueMixes` that use the name. A cue mix without ports is not listed as missing or `beyondDevice`. `bus.remapPorts`
  for outputs also re-routes cue mixes, in the same undo step, and announces them with `cue.changed`. The port menus of
  Audio Connections show cue mixes in brackets after the busses ([routing.md](routing.md)).
- **Cue sends** (`channel.set` `cueSends`, p. 522). Every audio channel (audio, instrument, group and effect channels,
  folders' group channels) has a send to each cue mix, keyed by the cue's slot 1 to 8. Each has `on` (off by default),
  `level` in dB from -144 to the project's maximum volume (0 dB by default, clamped like the fader), `pan` from -1 to 1
  (centered by default), `preFader` (false by default: after the fader) and, for a cue mix wider than stereo, its own
  `surround` panner settings (front, height, width, rotation, centerDistribution, the divergences, lfe and sourceSize),
  as a send has them ([surround.md](surround.md)), and `speakerStates`. A send may be changed only for a slot that has a
  cue mix. MIDI and VCA channels have no cue sends. Lowering the project's maximum volume brings cue send levels above
  it down in the same undo step. Q-Link (`quickLink`, p. 461) passes cue sends on, levels and pans by as much as they
  moved, the switches as they are, surround settings and speaker states as given, or everything as given with
  `absolute`; no link group links them. Removing a cue mix clears its sends on every channel. Cue sends are document
  state: they undo with their channel, duplicate with it and save with the project.
- **Rendering** (pp. 522, 524). Each cue mix is an output bus node at the end of the render snapshot's busses that
  plays to its device ports, summed after the channels; it never feeds the main mix or a mixdown. Each cue send is a
  graph node (`cueSend`) that reads its channel's pre-fader tap before the fader (after the strip's sections) or its
  post-fader tap immediately after the fader and mute, before the channel panner and post-fader inserts. It applies its
  own balance panner for its cue mix's format, or the project's pan law on a mono channel, the surround panner with its
  `surround` settings when a mono or stereo channel sends into a cue mix wider than stereo, and its gain glides over one
  audio block, so switching it on or changing its level doesn't click. While a lane of its level reads, the gain comes
  from the lane frame by frame instead (see below), and the block the send starts to play in glides from the gain it had
  to the lane's values, as its static gain would. Post-fader sends follow the fader, mute and mute automation;
  pre-fader sends don't follow the mute button, unless the user setting `audio.mutePreSends` is on, and are silent
  while another channel's solo silences their channel or its track is disabled.
- **Cue send automation** (pp. 522, 888; [automation.md](automation.md)). A track's cue send level is an automation
  target, `cueSendLevel`, whose `number` is the cue mix's slot from 1 to 8 (`automationLane.add`, `parameter.list` as
  "Cue Send 1 level" in dB, up to the project's maximum volume). The lane is the track's, as the channel's other lanes
  are, and needs no cue mix: the send plays once the project has that cue mix. While the lane reads, the channel strip
  writes its value into the channel's controls for every frame and the cue send node plays that instead of its static
  level, so a curve glides without a new graph; the bottom of the static level, -144 dB, doesn't keep the lane out
  although its gain is 0, while a send that is off or bypassed, or a channel that is quiet before the fader, does.
  `channel.set`'s `cueSends` `level` and `parameter.set` touch the lane
  and write a point while a pass runs, as the fader does (p. 871), and Trim works on the lane as on a volume lane
  (p. 888): a pass in trim mode changes its trim curve, not its points. `automation.values` reports the played level,
  in the channel's `shown` as the `cueSends` entry, which the mixer's and the channel settings window's Cue Sends level
  knob follows; a drag of that knob writes the pass and lets go of it when the mouse is released, as a fader's does, and
  Q-Link moves another channel's cue send by as much as the played level moved, not the static one, whether the level
  comes from `channel.set` or from `parameter.set` on the `cueSendLevel` target.
- **Persistence.** Cue mixes and channel cue sends are saved in GNUbase's extra entry in the project file (not in
  `project.xml`). Projects saved before this feature have none and load unchanged.

## In the app

- **Control Room window** (pp. 523–529). `resources/ui/control-room.rml`, a window of its own that the UI command
  `window.controlRoom` opens and closes: Studio > Control Room, and Open Control Room on the page below. It has a
  section for the control room channel, the phones, the talkback and each of the project's cue mixes, with their
  switches, source, levels and, for the control room channel, the monitor, the reference level with its switch (Ref,
  Use Reference Level, which keeps the level at the reference level while it is on, p. 527) and the listen level and
  dim; the control room channel's section also has the metronome click's switch, level and pan, the
  AFL/PFL listen mode and its signal meter, and every source select has its signal indicator, lit from
  `controlRoom.meters`; a Channels section has the speaker solo switches, disabled for speakers the main mix does not
  have (p. 524), and a Downmix Presets section the selected preset of the selected monitor (pp. 527–528): a selector of
  the monitor's presets (`[room-field=downmixPreset]`) with Add (`#downmix-add`) and Remove (`#downmix-remove`), which
  send `controlRoom.addDownmixPreset` and `controlRoom.removeDownmixPreset` and is off for a monitor's last preset, then
  the preset's output configuration and downmix levels, the center, LFE, surround, side and top ones and the global
  gain, and the LFE low-pass and the Lt/Rt encoding with its phase shift (p. 835), whose switches are off for a main mix
  without an LFE channel, and for the encoding one that is not 5.1 downmixed to stereo. They follow the selected monitor
  and change `controlRoom.setChannel`; below them each channel's input gain and phase, which the reference has on an
  Inserts tab. While the control room is disabled it offers to enable it.
  A level's drag is heard at once and saved when it ends. Ctrl-click sets the control room's and the phones' level to
  the reference level (pp. 526–527) and the others to their defaults. A source without its cue mix or external input
  stays and is listed as missing. The Talk button latches the talkback on a click and is momentary when held (p. 528). A
  cue channel's section opens, on a right click, the cue mix context menu (pp. 530–532): for this cue channel or for all
  of them, over the channels selected in the mixers, it changes the cue send levels (`cue.applyToSends` `changeLevels`,
  with the cue value dialog that asks for the level and Relative Mode, which moves the existing levels by it instead of
  setting them), copies the selected channels' fader levels to the sends and makes them pre-fader (`useMixLevels`),
  copies their pans (`usePanSettings`), and switches the sends on (`activate`), off (`deactivate`) or back to off, 0 dB
  and after the fader (`reset`).
- **Control Room page** (p. 40). The Control Room tab of Audio Connections (`#connections-cues`,
  `resources/ui/audio-connections.rml`) has Enable Control Room, Open Control Room and Add Channel (External Input,
  Talkback, Phones, Monitor), and lists the control room's channels (`.connection-room[room=<type><number>]`) with their
  name, format, device ports and Remove, which send the `controlRoom` commands; external inputs and the talkback offer
  input ports. The port menus name them in brackets while the control room is enabled. Below them it lists the cue mixes
  (`.connection-cue[cue=<slot>]`), each with its name (committed with Return), its format (mono or stereo, p. 522), a
  device port per channel and Remove. Add Cue Mix (`#connections-add-cue`) adds a stereo one without ports, and is
  disabled while there are eight. Everything sends `cue.add`, `cue.set` and `cue.remove`, one undo step each. A cue mix
  can use a device port that a bus or another cue mix uses, and they add up there, as busses that share a port do
  ([busses.md](busses.md)); the reference doesn't let a control room channel share a port with a bus (p. 520).
  Above the channels, the page stores them as presets of the user's own: `#room-preset-name` with Store
  (`#room-preset-save`) sends `controlRoom.savePreset`; the selector `#room-preset` lists what `controlRoom.presets`
  has, and applying one sends `controlRoom.applyPreset`, which Apply (`#room-preset-apply`) repeats, and Remove
  (`#room-preset-remove`, off while none is selected) sends `controlRoom.removePreset`. The page follows the presets
  that another client saves or removes. What the Main tab sets stays as it is when a preset comes back, and a cue mix
  is the project's, not the control room's.
- **Cue Sends section** (pp. 492, 512). The mixer windows' strips and the channel settings window have the section
  `cueSends`, hidden until Set up Window Layout shows it; the project window's mixer has none, as in the reference. An
  audio channel's section has a row for every cue mix, by slot (`[cue=<slot>]`): the slot's number switches the send on
  and off, then the cue mix's name, Pre (pre-fader), the level, up to the project's maximum volume, and the pan, which
  is disabled where a mono channel plays into a mono cue mix, and for every cue mix on a channel wider than stereo, such
  as 5.1. Ctrl-click sets the level to 0 dB and the pan to the center. A row comes and goes with its cue mix. In a
  strip of the default width a row has two lines: the switch and the name, and below them Pre, the level and the pan.
  The controls send `channel.set` `cueSends`, a drag as one undo step, with the toolbar's Abs and Q-Link. The section
  has room for the Bypass row and four such rows, or for eight on one line in a wide strip, and scrolls to the
  others. **Cue Sends
  Bypass** (p. 512) at the top of the section, like the equalizer's, is a Bypass button (`channel.set`
  `cueSendsBypass`): while it is on, none of the channel's cue sends plays, before or after the fader. With Q-Link it
  goes to the other selected channels, as `panBypass` does. It is document state: it undoes with its channel and
  saves with the project.

- **Control Room panel** (pp. 520, 524–528). The control room in the right zone of the project window and of the mixer
  windows (`src/ui/controlroompanel.h`, `resources/styles/control-room-panel.rcss`): the UI command
  `window.controlRoomPanel` shows it as the project window's right-zone tab with the zone, and a mixer window has it
  there too, since its right zone has it as its only tab (p. 520, [mixer-window.md](mixer-window.md)):
  `window.rightZone` (Mod+Alt+R), Set up Window Layout's Right Zone or, in a mixer, the toolbar's Show/Hide Right Zone
  shows and hides that zone. Its root names the feature's help text (`help.dialog.controlRoom`) and page. A section per
  channel that plays something, the control room channel first, with its controls named as the window's, by `room-type`,
  `room-number` and `room-field`, so that a test finds them the same way: On, Dim, Listen and Click, its source with its
  signal indicator, lit from `controlRoom.meters`, its level, the monitor it plays on when the control room has
  monitors, and its signal meter, which shows its loudest channel. Below the level, the control room channel's section
  has the click's level and pan, its dim volume, its reference level and Ref (`[room-field=reference]`), its switch,
  which keeps the level at the reference level while it is on (p. 527), then the AFL/PFL listen mode and the listen
  bus's level and dim, which are the user settings `audio.listenLevel` and `audio.listenDim` rather than the control
  room's: the panel sets
  them with `settings.set` and follows them through `settings.changed` (pp. 527–528). A Channels section displays the
  speakers of the main mix (p. 524, `[speaker=L]` and so on, from the bus that is the main mix, followed as busses
  change) with the section's solo switches, off for the speakers the main mix lacks, as in the window. A Monitors
  section selects the monitor the control room channel plays on and, below it, the downmix preset it plays, by number
  (pp. 527–528; Add and Remove, the preset's output configuration and its levels stay in the window). Then the phones,
  with their On, Listen and Click, their source, their level and their click's level and pan, and a section per cue mix
  of the project, which takes the Talkback and the metronome's Click where the other channels listen and click (p. 524),
  with its source, its level, the talkback's level and the click's level and pan. A section per external input, and one
  for the talkback, has its Input Gain and Phase (pp. 529–530); the talkback's also has Talk, Dim Cues and the talk dim,
  which is how far the other channels are turned down while it talks (pp. 522, 528). Its Talk is a switch, which
  switches the talkback on and off, and its tooltip says so, where the window's latches on a click and is momentary while
  held (p. 528). The switches, sources, lists and
  levels send `controlRoom.set` or `controlRoom.setChannel`, a level's steps without saving them and its last one saving
  them when the drag ends (p. 527); a refused change shows its message at the panel's bottom. The panel shows every
  `controlRoom.changed`, which carries the whole control room, so what another client changes shows there too, and reads
  the project, for the cue mixes and the main mix's speakers, only as they come and go, through the project reads the
  views share. The lists it writes send their Change as it writes them, while it shows the markup (`SetInnerRML` for an
  option marked selected, else `SetValue`), so none follows the markup, and a value the control room has isn't a change;
  only a list whose value matches none of its options reports its first option in the next update. Disabled, its
  sections make way for Enable Control Room, which enables it.
- **Input Routing** (p. 522). The inspector's Input Routing list and the mixers' Routing sections list the control
  room's external inputs, by number ("External Input 1" to "External Input 6"), right after the input busses, and then
  the talkback, so that an audio track records one of them instead of a bus. A choice is the list's value
  `controlRoom/external/<number>` or `controlRoom/talkback/1`, which the list sends as `channel.set` `controlRoomInput`
  and shows as the channel's choice; the channel's `input` is No Bus then, and choosing No Bus or a bus clears it again
  (a bus clears it as it takes the input's place). The list
  follows `controlRoom.changed`, and a channel that this computer's control room doesn't have stays the track's choice,
  which the list offers as "External Input 2 (Not Connected)" or "Talkback (Not Connected)": it plays silence and plays
  again when the channel comes back. A track that records a control room input shows it in both places, the inspector
  and the mixers, which read the control room once when they open.

- **Functions menu** (p. 462). The mixers' Functions menu has Control Room Cue Channels (p. 462): a submenu per cue
  mix that switches its cue channel on and off (`controlRoom.setChannel` `on`) and sets its level or its click's pan in
  the cue value dialog (`controlRoom.setChannel` `level` or `clickPan`, the only pan p. 524 gives a cue channel).
- **Preferences** (pp. 1624–1625). The VST - Control Room page of the preferences dialog
  ([preferences.md](preferences.md)) has Show Control Room Volume in Transport Panel (`audio.controlRoomShowVolume`, on
  by default): while the control room is enabled, the transport bar and transport panel show its level in a field that
  sets it (Ctrl-click sets the reference level; a drag's steps are heard at once and saved when it ends)
  ([transport-bar.md](transport-bar.md)). Use Phones Channel as Preview Channel (`audio.controlRoomPhonesPreview`, off
  by default): while the control room is enabled with a phones channel, auditions and previews play on the phones
  channel at its level instead of on the control room channel's monitors ([audition.md](audition.md)). Exclusive Device
  Ports for Monitor Channels (`audio.controlRoomExclusiveMonitorPorts`, off by default): monitor channels take a device
  port from every other channel, monitors included, instead of sharing it with them (p. 521). The page's other four
  settings, Auto Disable Talkback Mode, Dim Cue during Talkback, Reference Level and Main Dim Volume (p. 1625), are in
  the Control Room window, as Auto Disable Talkback, Dim Cues, Reference Level and Dim Volume (`autoDisableTalkback`,
  `dimCues`, `referenceLevel` and `dimLevel`).
- **Cue value dialog** (`resources/ui/cue-value.rml`, pp. 462, 531-532). One `<dialog>` document serves both: with its
  attribute `mode` "sends" it is Change Cue Sends Levels (pp. 531-532) for the channels selected in the mixers, with
  the cue mix's `slot`, or all of them with `all`, and OK sends `cue.applyToSends` `changeLevels` with the level and
  the Relative Mode; without Relative Mode the level's maximum is the project's maximum volume, as for the cue send
  knobs in the mixer. With `mode` "channel" it asks for a cue channel's `level` (up to 6 dB, as in the Control Room
  window) or `clickPan`, and OK sends `controlRoom.setChannel` with the `number` and the `field`. The Control Room
  window opens it with `gnubase.ui.openDialog` ([ui-lua.md](ui-lua.md)); the mixers load it next to their own document,
  as `openDialog` shows its dialogs. Enter confirms it, Escape cancels it.

## Not yet

Of the control room (#191): inserts of its channels and the presets that save them (pp. 528–530). The panel leaves
to the Control Room window the downmix presets' Add and Remove with the preset's output configuration and levels,
the cue mix context menu, Auto Disable Talkback (pp. 522, 528), the Input Gain and Phase of the monitors and the
phones (pp. 521, 529–530), and the Talk button's momentary mode, which a held click gives in the window. A cue
send's On, pre/post switch and pan have no lanes: the reference automates the cue send's level (p. 888).
A modulator cannot move a cue send's level: `modulator.set` takes the fader's, pan's, sends', channel strip's,
instrument's and plugins' parameters, and a cue send's level lane is none of them.

## Checks

- `tests/controlroom_tests.cpp`, sample by sample against the device's input: the metronome click on the control room
  channel, the phones and the cue channels, at its level and panned, gliding in; the listen bus after the fader and pan
  (AFL) or before them (PFL), in the control room channel and in the phones; the signal meter and the sources'
  indicators in `meter.get` and their reset; the control room channel's level, dim and switch on the monitor while the
  main mix plays on as it is, gliding over a block; a second, mono monitor with input gain and inverted phase instead of
  the first; monitors taking the main mix's ports; everything as before once disabled; the control room, the phones and
  a cue channel playing the mix, a cue mix or an external input, and one that is gone; the talkback on the cue channels
  that have it, the talk dim and Auto Disable Talkback; listening channels in the control room and the phones, and the
  main mix's meter; a removed channel's levels waiting for the new graph; and the commands: limits, refusals, shared and
  taken ports, renumbering, unsaved steps, a restart, `audio.ports` and a change of the setting itself; Exclusive Device
  Ports for Monitor Channels keeping monitors from sharing their ports; auditions playing on the phones channel when Use
  Phones Channel as Preview Channel is on, and on the monitors while it is off; the speaker solos on a 5.1 main mix,
  their groups adding up, in the center and on the front channels, fading over a block without a new graph, and leaving
  out speakers a stereo main mix lacks; a monitor's downmix preset levels gliding over a block without a new graph, its
  output configuration converted to the monitor's format so speakers the monitor lacks fold as on the busses, the
  preset's format following the monitor's until one is chosen, with a saved setting from before them, a restart, and
  the solos lasting only for the session; the side and top levels of a 7.1.4 main mix moving those speakers alone; a
  monitor's several presets, each with its own levels and output configuration, a new one at 0 dB in the monitor's own
  configuration and selected, the preset selected playing and building the graph only when its configuration differs,
  the last preset kept, and a saved setting whose downmix becomes the first preset; the user's own presets of the
  channels, saved with their names, formats, ports, gains, phases and downmix presets and the Exclusive Device Ports
  setting, one applied to another studio's room, what the channels play, their levels and their switches left alone,
  one of the same name replacing the first, removing one, and the presets surviving a restart; the preset's LFE
  low-pass turning the LFE channel of a 5.1 main mix down above 120 Hz and leaving the other speakers as they are, and
  that channel going on without a jump when a track added during playback builds a graph again; its Lt/Rt encoding
  carrying one surround channel in both outputs, at 0.872 and 0.490 with opposite signs, and the front speakers as
  without it, setting the surround level to -1.2 dB when it is switched on and only encoding a 5.1 main mix that the
  preset downmixes to stereo, and its phase shift turning the surround channels by 90 degrees from the front ones, and
  doing nothing without the encoding; and Use Reference Level setting the level to the reference level, following it
  while it is on, switching off with a level of its own and playing the dim on top of it.
- `tests/controlroom_ui_tests.cpp`: the Control Room page enabling the control room and adding, connecting, renaming and
  removing channels; the Control Room window's switches, sources, monitor and levels, Use Reference Level, whose level
  follows the reference level and switches off with a level of its own, a cue channel's talkback, Ctrl-click on the
  levels, a missing source kept, and following other clients; its click, listen
  mode, signal meter and source indicators, and the Talk button latching on a click and going momentary when held; its
  speaker solo switches, disabled for the speakers the main mix lacks, and the Downmix Presets section following the
  selected monitor's levels and output configuration without changing the monitor's own format or ports, with its side
  and top levels, and its preset selector with Add and Remove, which add a selected preset and remove one, off for a
  monitor's last, and its LFE low-pass and Lt/Rt switches, off where the main mix allows neither; the Control Room
  panel in the right zone, which the key command shows there: the speakers of a
  stereo main mix with the switches for the ones it lacks off, a 5.1 main mix with all of them, its solo, the control
  room channel's switches, source, level and the level saved when its drag ends, the phones' switch, the cue channel's
  level, talkback and click, another client's change, and the Enable Control Room button on the disabled panel; and
  that the panel reads the project for a cue mix that comes but not for a level drag, and that opening it, and a
  section rebuilt, send nothing to the control room; and that the panel sets the control room channel's click level and
  pan, its dim volume and its reference level, Ref setting the level to it, the AFL/PFL listen mode and the listen bus's
  level and dim, which it shows as another client changes them, the phones' and the cue channels' click level and pan
  and a cue channel's talkback level, the talkback's Talk, Dim Cues and talk dim with its and the external inputs' input
  gain and phase, and the selected monitor's downmix presets, which it lists, selects and follows.
  `tests/mixerwindow_tests.cpp` has a mixer window's right zone showing it, opened by the toolbar's Show/Hide Right
  Zone, and its switches setting the control room.
  `tests/localizeddialogs_ui_tests.cpp` audits the window and the panel in pseudo mode.
- `tests/recording_tests.cpp`: a track recording an external input of the control room, whose take is the device
  input after the channel's input gain and phase and before its inserts; the talkback as a track's input, which
  needs neither talk nor a cue channel; and a project that saves the choice, a channel that is not there leaving the
  input silent while the choice stays, and the channel coming back playing it again.
- `tests/inspector_tests.cpp`: the inspector's Input Routing list offers the control room's external inputs, by number,
  and its talkback beside the input busses, chosen through `channel.set` and shown as the channel's choice, and a
  channel the control room doesn't have listed as not connected with the choice kept.
- `tests/mixerwindow_tests.cpp`: a mixer's Input Routing list offers them too, and says which one is not connected.
- `tests/audioconnections_ui_tests.cpp`: the input choices name the control room's external inputs and its talkback,
  after the input busses, and the one a track records that is gone.
- `tests/cuemixes_tests.cpp`: eight cue mixes render on their own hardware outputs while the main mix stays the track
  alone; a cue send's level lane plays through its send while the main mix stays the track alone, and its static level
  plays again while the lane doesn't read; a cue send level set during a write pass lands in its lane, at the position
  playback was; a cue send level lane keeps a trim curve of at most the whole range, which plays added to its points,
  and a pass in trim mode changes it and not the points; its target validates (the slot 1 to 8, no MIDI channel, no
  bus), is one of the channel's parameters as "Cue Send 1 level" in dB, changes through `parameter.set` as through
  `channel.set`, and the lane, its points and its trim curve are saved with the project; cue sends follow the fader or
  play before it, pan (including a mono channel with the pan law), switch off and keep playing while muted before the
  fader; `cue.add`, `cue.set`, `cue.remove` and `channel.set` `cueSends` validate, clamp, undo and round-trip in
  GNUbase's entry, and projects without cue mix data load unchanged; `audio.ports` lists cue mixes with their ports,
  users and missing ports, and `bus.remapPorts` re-routes a cue mix opened on a smaller device, which then plays, in one
  undo step; a mono cue send into a 5.1 cue mix places its audio with the cue send's surround panner settings, kept
  across undo and the project round-trip and refused out of range.
- `tests/linkgroups_tests.cpp`: `quickLink` passes cue sends on relatively, or as given with `absolute`, their surround
  settings and speaker states as given, skips MIDI channels, and a link group with `sends` doesn't.
- `tests/automationvalues_tests.cpp`: a cue send's level is in the channel's `shown` as the `cueSends` entry while its
  lane reads, in the channel's own shape beside the static level, and gone again once the lane doesn't read; a change
  of the level moves Q-Link's followers by as much as the played level moved, like a send's; and the channel settings
  window's cue send knob shows the played level, writes its lane on a drag and punches out when it is let go.
- `tests/audioconnections_ui_tests.cpp`: the device port menu names cue mixes and follows their changes; the Control
  Room page adds, renames, formats, connects, collapses and removes cue mixes, up to eight, and leaves a new one without
  ports, and stores the channels as presets, applies one so that the page shows the ports it brings back, and removes
  one, also following another client's. `tests/localizeddialogs_ui_tests.cpp` audits the page in pseudo mode.
- `tests/mixerwindow_tests.cpp`: the Cue Sends section shows eight cue mixes by name on an audio channel, none on a MIDI
  channel, a bus or in the project window's mixer; its controls change the last one's send; another client's values,
  names, maximum volume, removal and undo show; the pan is disabled from mono to mono; at the default
  strip width a cue send takes two lines and four show.

- `tests/cuemixes_tests.cpp` also has `cue.applyToSends`'s functions on the given channels' cue sends, for one cue
  mix or all of them: validation, clamping, the MIDI channels left alone, undo, and Cue Sends Bypass silencing a
  channel's cue sends, before and after the fader, with the project round-trip, the MIDI channel's refusal and Q-Link
  passing the bypass on to the other channels.
- `tests/controlroom_ui_tests.cpp` also has the Control Room window's cue mix context menu applying its functions to the
  selected channels, its Change Cue Sends Levels dialog with Relative Mode, OK and Escape, and the mixers' Functions
  menu's Control Room Cue Channels: the cue channel's on, its level, and its click pan read back from `controlRoom.get`.
- `tests/channelsettings_tests.cpp`: the Cue Sends section in the channel settings window, with its Cue Sends Bypass
  button.
- `tests/preferences_tests.cpp`: the Control Room preferences' defaults, types and preference flags.
  `tests/transportbar_tests.cpp`: the transport bar and panel showing the control room's level while it is enabled and
  `audio.controlRoomShowVolume` is on, setting it by typing and Ctrl-click, and hiding it with the setting or when the
  control room is disabled.
