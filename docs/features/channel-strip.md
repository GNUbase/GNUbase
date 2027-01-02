# Channel strip

The sections of an audio channel before its fader (#107, reference manual pp. 463–489): the pre section, the
equalizer and the strip's dynamics, and their controls in the mixer. The fader and the panner are in
[mixer.md](mixer.md), the mixer itself in [mixer-window.md](mixer-window.md).

## In the engine

- **Settings** are part of the channel (`Channel::sections`, `ChannelSections` in `src/engine/document/document.h`),
  in `project.get` as its `pre`, `eq` and `strip` objects, changed with `channel.set`: each object changes only what
  it has, an EQ band is picked by its `band` (1 to 4). Values out of range, slopes other than 6, 12, 24, 36 and 48 dB
  per octave and band types a band can't have are refused; MIDI channels have no sections. `channel.set`'s parameter
  schema has each section's fields with their types, ranges and choices (#636), so MCP clients can check a call and
  find the fields without reading the description; the schema refuses unknown fields too. Every change is an undo
  step, copied by `track.duplicate` and saved in GNUbase's extra entry; files from before have every section off.
- **Input and output busses** (#636) have the same `ChannelSections`, in `project.get` and `bus.set` as `pre`, `eq` and
  `strip`, with the same nested schemas, validation and partial updates. They are saved in the project extra entry and
  restored by undo and redo; older projects default to unity gain with every processor off. `BusStrip` applies pre gain,
  phase and cuts, then the strip's modules and the EQ in their order, before the bus fader and meter. Its DSP state and
  pre-gain ramp survive graph rebuilds, and an unchanged setting does not restart a ramp. The limiter reports its 1 ms
  look-ahead to graph delay compensation while enabled. Input-bus processing is printed into recordings, including when
  several armed tracks share the bus; the track's own sections still affect playback and monitoring only. Output-bus
  processing affects device output, bus recordings and mixdown. Child busses process at their own graph nodes, before
  their output parent or after their input parent. User bus-configuration presets, Default presets and the last used
  configuration keep the sections of parent and child busses, including when a new project or a restarted engine
  restores them. Older configurations omit sections and load with them off; invalid section settings are refused.
- **Pre** (pp. 473–474): `gain` (-24 to +24 dB), `phase` (inverts the polarity), and a `lowCut` (20 Hz to 20 kHz) and
  a `highCut` (50 Hz to 20 kHz), each `on` with its `frequency` and `slope` (default 12 dB per octave).
- **Equalizer** (pp. 479–480): four bands, each `on` with its `type`, `frequency` (20 Hz to 20 kHz), `gain` (±24 dB)
  and `q` (0.1 to 12). Bands 2 and 3 are bells; band 1 can also be a low shelf or a low cut, band 4 a high shelf or a
  high cut, cuts at 12 dB per octave. `bypass` turns them all off.
- **Strip** (pp. 481–488): a noise `gate` (threshold, range, attack, release), a `compressor` (threshold, ratio,
  attack, release, makeup gain) and a brickwall `limiter` (threshold, the highest level any sample leaves at, and
  release; 1 ms of look-ahead), each with `on`; and the modules below.
- **Compressor types** (#3370, pp. 482–484, 505–507): `compressor.type` chooses the `standard` compressor, the `tube` or
  the `vintage` one, whose settings are in `tubeCompressor` and `vintageCompressor`. Those two have a fixed threshold of
  -20 dB, over which their `input` gain pushes the signal, and an `output` gain, `attack`, `release`, a `mix` with the
  input and a `ratio`: `low` (3:1) or `high` (10:1) for the tube compressor, `2:1`, `4:1`, `8:1` or `20:1` for the
  vintage one. The tube compressor's `drive` bends the compressed signal along the tube's curve, not at all at 0 dB, and
  `character` keeps the lows out of that and adds overtones to the highs. With the vintage compressor's `punch` the
  reduction sets in over 10 ms more, so that the start of a sound passes even with a short attack.
- **Automatic release and makeup** (#3370, pp. 482–488): with `autoRelease` the gate, each compressor and the limiters
  (not the maximizer) find their release from the sound: the squared ratio of its average to its peak level over 200 ms,
  from 10 ms after hits to 500 ms while a sound holds (`dsp::AutoRelease`). The standard compressor's `autoMakeup` gives
  back half of what a signal at 0 dB loses, instead of the makeup gain.
- **Details of the standard compressor** (#3370, p. 505): `softKnee`, on by default, bends the curve over 6 dB around the
  threshold; `highRatio` is 20:1 instead of the ratio; `hold` (up to 5 s) keeps the reduction for that long after it last
  grew, before the release begins; `analysis` goes from the signal's peaks at 0 % to its RMS level over 10 ms at 100 %;
  `dryMix` adds that much of the input to the output.
- **Detection filters** (#3370, pp. 482, 506): with `filter` the gate and the tube compressor detect what a filter at
  `filterFrequency` with the Q `filterQ` lets through, a band-pass for the gate and `filterType` (`lowPass`, `bandPass`
  or `highPass`) for the tube compressor; `listen` plays that instead of the module's output.
- **Side-chains** (#3370, pp. 482–486): the gate, the compressor of any type and the tools have a side-chain input each.
  `channel.setSideChain` gives a channel's strip their sources, a list as a plugin's
  ([plugin-slots.md](plugin-slots.md#side-chain-sources-74)) with the inputs 0 for the gate, 1 for the compressor and 2
  for the tools, and `channel.sideChainRouting` describes them. While a module's `sideChain` switch is on and it has a
  source, it goes by that instead of the channel's own sound, with the gate's or tube compressor's filter on it. The
  channel has them as `stripSideChain`; loops are refused, a removed channel's go, and the copy of a track has none. The
  sources are sends into the channel's own node (`RenderChannel::stripSideChain`), which then is apart from its source's,
  so that the graph lines them up with the audio that reaches the strip. `channel.setSideChain` and
  `channel.sideChainRouting` take a bus too, whose sources are its `stripSideChain` and meet the audio behind a source
  node (`hasSource`). An output, a direct route or a send of a channel can go into the strip of a channel with audio as
  well: the channel is its destination, and its `sideChainInput` is 1000 (`g_stripSideChainInput`) plus the module's
  input. As with the plugins on a bus, a bus's strip takes sources only.
- **Tools** (#3370, pp. 485–486): `tools` has `on` and the `type` that plays, `deEsser` or `envelopeShaper`, whose
  settings are in objects of their own, so that they stay while the other one plays. The `deEsser` lowers the band from
  `lowFrequency` to `highFrequency` with a bell filter while that band is above the `threshold`, by the share of what is
  above it that `reduction` says (up to 24 dB), and lets go over its `release`. With `autoThreshold` the threshold is 12
  dB below the signal's own level, and a signal below -30 dB passes as it is. `solo` plays the band only, `diff` what
  the de-esser takes away. The `envelopeShaper` raises or lowers the starts of sounds (`attack`, over `attackLength`)
  and their ends (`release`) by up to 20 dB, whatever their level, and has an `output` gain.
- **Saturation** (pp. 486–487): `saturation` has `on` and the `type`: `tape`, a symmetric curve with odd overtones, or
  `tube`, a lopsided one with even ones too. `drive` pushes the signal into it; after it come a shelf at 100 Hz
  (`lowFilter`, its gain), a cut of 12 dB per octave (`highFilter`, its frequency, off at 20 kHz) and the `output` gain.
  For tape, `dual` runs two machines one after the other, which share the drive, and `autoGain` takes half of the
  drive's decibels back.
- **Tape machine** (#3370, p. 486): the saturation's third type, `tapeMachine`, has settings of its own. It saturates the
  band from `lowFrequency` to `highFrequency` only, whose edges are off at 20 Hz and 20 kHz, and leaves the rest as it is:
  the band goes through tanh(k x) / k, which doesn't bend at a `saturation` of 0 %, with up to 7 dB more level for quiet
  sounds. `highAdjust` is a shelf at 6 kHz on the saturated band, which `highAdjustOn` switches, `solo` plays the band
  only, and `output` is the level of everything (`dsp::TapeMachine`).
- **Limiters and maximizer** (pp. 487–488, 507–508): `limiter.type` chooses between the `brickwall` limiter, the
  `standard` limiter, whose settings are in `standardLimiter`: `input`, the gain into the limiting, `output`, the highest
  level, and `release`, and the `maximizer`, whose settings are in `maximizer`: `optimize`, the gain into the limiting,
  `output`, the highest level, `mix`, the limited signal's share, whose rest is the input, not limited, `softClip`, which
  bends peaks from 3.5 dB over the output down to it, and the `mode`. The `classic` one releases over 50 ms; the `modern`
  one has a `release` and `recover`, the share of the reduction that goes within 5 ms when the release begins. All of
  them are one core with the same 1 ms of look-ahead.
- **Signal flow**: the channel's source (what plays or the input), then the pre gain and phase and the cut filters, then
  the plugin slots, then the gate, the compressor, the equalizer, the tools, the saturation and the limiter or
  maximizer, then the fader and the panner. This is the reference's default order of the strip's modules (p. 504).
- **Moving the modules** (#3370, pp. 481, 504): `strip.order` lists all six (`gate`, `compressor`, `equalizer`, `tools`,
  `saturation` and `limiter`) in the order the signal passes them. Another order plays after the sound faded out over 5 ms
  and fades in again, unless at most one of them is running, when it makes no difference. What the limiter's look-ahead
  delays is late for the modules after it: so are their side-chain inputs and their automation then
  (`AutomationDelays::section`).
- **Before or after the inserts** (#3370, p. 503): `strip.preInserts` puts the modules before the pre-fader slots instead of
  after them. The graph then has a node for them between the source and the first slot (`graph::NodeKind::StripModules`,
  `ModulesStrip`), which has their latency and side-chain inputs; without pre-fader slots the place makes no
  difference and the channel's node plays them. A freeze file rendered through pre-fader slots holds them too
  (`frozen.strip`), so a frozen track doesn't play them again.
- **The gate's state** (#3370, p. 482): `meter.get` has each channel's and bus's `gateState`, `open`, `between` or `closed`,
  the most closed it was in the last 100 ms, or null while the gate is off. It is open and closed from 99 % of the way on.
- **Equalizer presets** (#3370, p. 481): `channel.saveEqPreset`, `channel.eqPresets`, `channel.loadEqPreset` and
  `channel.removeEqPreset` do with the `eq` object what the commands below do with the strip, in
  `EQ Presets/<name>.eqpreset`.
- **Strip presets** (#3370, pp. 488–489): `channel.saveStripPreset` (`channel`, a channel with audio or a bus, and
  `name`) saves every setting of its `strip`, the order of its modules included, without `preInserts`, the pre section and
  the equalizer, as
  `Strip Presets/<name>.strippreset` in the settings folder, `channel.stripPresets` lists them and
  `channel.removeStripPreset` removes one. `channel.loadStripPreset` gives one to a channel or bus in one undo step, as `channel.set` or `bus.set`
  does, so it passes on to linked channels and writes automation; what a preset leaves out gets its default.
  Instead of a name, `path` loads a file, as the media rack finds them.
- **Processing**: `StripSections` (`src/engine/audio/stripsections.h`) runs the sections on the DSP cores of the
  built-in effects ([processors.md](processors.md)): one `dsp::Equalizer` for the cuts (its first and last band),
  another for the four bands, the gate, compressor and limiter cores, the drum chain's transient shaper as the envelope
  shaper, and the tube and vintage compressors (`DrivenCompressor`), the detection filter (`StripDetector`), the de-esser
  and the saturation in `src/engine/dsp/stripmodules.h`. The channel keeps it across graph
  rebuilds (`ChannelState`). Its values arrive as parameter events from the channel's `AutomationPlayer`, with the
  fader's (parameter `g_stripEvents` plus the parameter's id): the static values whenever they change, and the
  automation as it plays. It applies each one at its sample on the audio thread, splitting the block there, without
  allocating. The pre gain glides along the events' ramps frame by frame, like the fader, and over 5 ms to a new static
  value; the phase glides over 20 ms through zero; the equalizers glide their bands, and a band that is off takes its
  settings at once, so that it comes in at them, and a band's switch, type or slope sent again unchanged starts no
  morph, so resending every band glides as sending only the one that changed (`dsp::Equalizer` ignores a value a band
  already has); dynamics start afresh when they come on, and the modules but the limiter crossfade with their input over
  5 ms when they switch on or off, so neither the compressor's reduction and makeup nor a closed gate jumps in or out;
  the tools and the compressors do so with each other when their type changes. The user setting `audio.eqTransition` switches that: soft,
  the default, is this gliding; quick makes the cuts and the equalizer take their changes at once, as EQ/Filter
  Transition in the mixers' Functions menu sets it (pp. 461-462). Sections that are off cost nothing: an equalizer runs
  while a band is on and 100 ms after the last one went off, to glide out, and the output of a strip with everything off
  is bit-identical to its input. The limiter's look-ahead counts in the channel node's latency while it is on or a lane
  of its switch plays (`ChannelStrip::latency`), and the limiter runs only while it counts, so that it never delays a
  channel by more than the latency its graph reports: a `channel.set` that turns it on reaches the old strip, which
  reports none, before the program with the new strips arrives. While such a lane has it off, it runs bypassed, so the
  latency stays and the switch doesn't click. A bypassed limiter only delays the signal, but its detector and gain keep
  running, so when the lane switches it on during a loud passage its gain is ready from the first frame and nothing is
  hard-clipped at the threshold; when the lane switches it off, its gain stops being applied from that sample on, so the
  level steps up by the reduction it was doing. A limiter that `channel.set` turns on changes the channel's latency, and
  the new graph's delay compensation starts it with its look-ahead (1 ms) of silence.
- **Gain reduction** (#2925): after each block the strip publishes by how many dB its gate, its compressor (without the
  makeup gain), its limiter or maximizer, its de-esser (`tools`; the envelope shaper has none) and the curve of its
  saturation reduced the level at most in it (`ReductionMeter`, [metering.md](metering.md)), which `meter.get` returns
  as a channel's or bus's `gainReduction`.
- **The equalizer's response** (#2922): `engine::eqResponse` (`src/engine/audio/eqresponse.h`) gives the gain of a strip's
  bands and cuts that are on at any frequencies, from the same `dsp::Equalizer` designs that filter the sound, for the
  curve display.
- **Parameters and automation** (#658): every setting is a parameter with a target of type `strip` and an id
  (`StripParameter`, `src/engine/document/stripparameters.h`), in `parameter.list`, `parameter.get` and `parameter.set`
  with its range, unit and options, and a target of automation lanes ([automation.md](automation.md),
  [parameters.md](parameters.md)): the pre section 0 to 7 (gain, phase, then the low and the high cut's switch,
  frequency and slope), the EQ's bypass 10 and band n's switch, type (bands 1 and 4: bell, shelf, cut), frequency, gain
  and Q at 10n+1 to 10n+5, the gate 50 to 59, the compressor 60 to 68, the limiter 70 to 73 and 78, the maximizer 74 to
  77, 79, 150 and 151, the standard limiter 152 to 155, the tube compressor 160 to 173, the vintage compressor 180 to
  187, the standard compressor's details 190 to 194, the tape machine 200 to 206, the side-chain switches 110 to 112, the tools 120 and 121, the de-esser 122 to 129, the envelope shaper 130 to 133
  and the saturation 140 to 147, each switch first. `g_stripFields` in the same file has the keys of the settings in
  `StripModules`, those that came with #3370, from which the JSON, the schemas and the values of the parameters are made. Switches are 0 or 1, the slopes (6 to
  48 dB per octave) and band types stepped choices, so their lanes are step curves. `automationLane.targets` groups them
  as Pre, Equalizer and Strip. `parameter.set` of the equalizer's and the dynamics' parameters passes the change on to
  the other channels of the channel's link group by as much as it moved, as `channel.set` does; the pre section's stays
  the channel's own, as with `channel.set` ([link-groups.md](link-groups.md)). A frozen track still plays the lanes of
  the sections after the plugin slots; its freeze file has the pre section's.

- **Bus automation** (#2339): the pre, equalizer and strip parameters of input and output busses have automation lanes,
  with the same ids, ranges and step curves as a channel's (`parameter.list`'s `strip` targets). A bus has no track, so
  its lanes are its own: `automationLane.add` takes `bus` instead of `track` (target type `strip`, one lane per
  parameter, `plugin` for a parameter of a plugin in a top-level bus's slots (#3045), or on a top-level output bus
  `directRoute`, [routing.md](routing.md)), `automationLane.list` and `automationLane.targets` take `bus` (the targets
  are grouped Pre, Equalizer, Strip and the plugins' names with the bus's lane for each), and `project.get`'s
  `automation` lists them with `track` 0 and their `bus`; the track-wise lists of lanes leave them out. The project
  window shows them on automation tracks in the bus's row ([automation-tracks.md](automation-tracks.md)), and the
  automation functions and range edits that act on every track take them too (#2761): `automation.delete`,
  `automation.fillGaps`, `automation.copy`, `automation.paste` and the `range.*` commands take the ids of busses in
  `tracks` as they take tracks', and without `tracks` every bus. Their points are musical (ticks), so they follow the
  tempo map. The lanes go with their plugin when it is removed or moves to another channel or bus, and undo brings them
  back. The lane is saved with the project and goes with its bus (`bus.remove` takes the lanes away in the same undo
  step; undo brings them back). Playing: the bus's `BusStrip` plays its `ChannelState::automation` like a channel's
  strip does, with the bus's settings as the static values (`busAutomation`, `RenderBus::automation`): a lane that reads
  and has points plays its curve before the bus fader, and a plugin lane plays at its slot behind the latency of the
  slots before it (`AutomationDelays::slots`); the others keep the setting, which glides to a new value over 5 ms for
  the pre gain, and the limiter's look-ahead counts in the bus's latency while the limiter is on or a lane of its switch
  plays. Writing: `bus.set`'s `pre`, `eq` and `strip` keys write the parameters they change as points of their lanes'
  write passes while playback runs, as `channel.set` does ([automation.md](automation.md)), with `released` ending a
  touch-mode pass; `parameter.set` and a plugin's own editor write the plugin's lanes while the lane or the bus writes
  (#3045); `bus.set`'s `writeAutomation` is the bus's W (saved with the project): every parameter of the bus writes, a
  parameter without a lane gets one, reading, at its first write, turning it on turns reading on for the bus's lanes in
  the same undo step and turning it off punches out the passes of the lanes that don't write themselves.
  `automation.punchOut` takes a `bus` as it takes a track. A bus's lanes don't follow events and don't link; they are in
  GNUbase's own entry of the project file, not in the DAWproject export.

## In the mixer

The mixer's strips (`ui::Mixer`) have three more sections of the docking set `channel`, hidden by default and shown
with Set up Window Layout: Pre (`.mixer-pre`), Equalizer (`.mixer-eq`) and Strip (`.mixer-strip`), on audio channels
and input/output busses; a track's strip also has the Quick Controls section (reference manual p. 495,
[quick-controls.md](quick-controls.md)). The fader section has the panner (p. 465): the pan bypass button
(`panBypass`) to the left of a knob (`.mixer-pan`) for `pan`, or while the channel has the combined panner (the strip
is `.combined`) two knobs for `panLeft` and `panRight`. A right click on a stereo channel's pan control opens
`#mixer-panner-menu` with Stereo Balance Panner and Stereo Combined Panner, checked by the channel's `panner`;
choosing sends `channel.set` `panner` as one undo step, and the strip switches between the balance knob and the
combined panner's knobs. Mono channels and MIDI pan have no such menu. A channel whose routing gives it no panner
(`pannerFor`: mono into mono, channels wider than stereo, no output) is `.no-panner`, which hides the panner and
keeps its place, so the faders line up. A MIDI channel's panner is a knob for MIDI pan (`midiPan`, 0 to 127, 64 by
default, none until set; the knob sends whole numbers), without pan bypass. Every control has a `param` attribute, the
path of its value in the channel's JSON (`pre.lowCut.on`, `eq.bands.3.gain`): toggle buttons for the switches, knobs
for gains, thresholds, ratios and Q, value fields in Hz for frequencies, and drop-down lists for the cut filters'
slopes (6 to 48 dB per octave) and the types of EQ bands 1 and 4 (Parametric, and Low or High Shelf or Cut). A change
sends `channel.set` for a track channel or `bus.set` for a bus with that value, a knob's or value field's drag, wheel
turns or held arrow key as one undo step (`EngineBinding::sendStep`, #716); the strip shows the engine's values after
every undo step, whichever client changed them.

The knobs' tooltips show their values, and a double click types one ([widgets.md](widgets.md), #2919). The Equalizer
section has the curve display `<eqdisplay>` above its bands ([widgets.md](widgets.md), #2922), larger and with labels in
the channel settings window: a click, drag or double click in it sends `channel.set` or `bus.set` with the band's
changes, a press and its drag as one undo step, and it follows the engine's settings and the automation as the knobs
do. In the Strip section a bar under each module's controls (`.mixer-reduction`, #2925) shows its gain reduction, full
at 30 dB, falling back by `meter.fallback` as the meters do and empty while the module is off.

The compressor, the tools, the saturation and the limiter have a list of their types beside their switch, and the section
shows the controls of the type that plays: `ui::channelstrip::g_moduleControls` lists them for the mixer and the
inspector, and an element's `strip-module` attribute (`tools.deEsser`, or `saturation.tape|tube` for two) says with which
types it shows. SC switches a module's side-chain. Each module is a `.strip-module` with a grip at its left: dragging
that up or down moves the module in the signal flow, with a line where it lands (`InsertRack::dragModule`), and the
equalizer has a row among them to be moved by. Beside the noise gate's switch is its state LED (`.strip-gate-state`): green
while it is open, red while it is closed and yellow in between. A right click on the section's header (`.mixer-strip-header`, in the
inspector the section's own) opens the strip preset menu (p. 488): Save Strip Preset..., Load Strip Preset and Delete
Strip Preset, the insert rack's chain menu ([plugin-slots.md](plugin-slots.md)) with the strip presets, Move Channel Strip
to Pre-Inserts or Post-Inserts Position (p. 503), which the Inserts section's menu has too, and Set up Side-Chain Routing,
which opens the plugins' Side-Chain Routing panel for the strip: its list chooses the module, whose
switch and sources it shows. The header of the Equalizer section, and the curve display, have the same menu for the
equalizer's presets, with Invert EQ Settings (p. 480), which turns every band's gain around in one undo step. Strip and
equalizer presets dropped from the media rack on those sections load onto the channel (p. 803). The lists of outputs, direct
routes and sends offer the strips' modules whose side-chain is on. A frequency can be typed as a note, with cents behind a
space ("A5 -23", p. 481).

Bus controls follow `bus.sections.changed` and `bus.volume.changed` in place, so each drag step needs no full project
read. Bus strips have the same section defaults, cut slopes, EQ types and controls as audio channels. Their sends,
panner and channel state buttons stay absent. MIDI and VCA strips have no Pre/EQ/Strip controls. A bus strip has the
Read and Write buttons of the automation row, without trim (#2339): R switches every lane of the bus in one undo step
and is disabled without lanes; W sends `bus.set`'s `writeAutomation`, or `automation.punchOut` of the bus while its
lanes write ([mixer-window.md](mixer-window.md)).

The inspector shows the same Pre, Equalizer and Strip sections for an audio track's channel, hidden until Set up
Sections shows them, with the same settings, ranges, choices and `channel.set` paths ([inspector.md](inspector.md)).

## Not yet

The EQ curve in the inspector, enlarged by a click and with a spectrum behind it. The channel settings window shows the
strip's sections for one channel ([channel-settings.md](channel-settings.md)). The mixers' Routing section is in [mixer-window.md](mixer-window.md). The
sends are in [routing.md](routing.md). Mapping the equalizer onto DAWproject's `Equalizer` device comes with DAWproject
devices.

## Checks

- `tests/channelstrip_tests.cpp`: `channel.set` changes, refuses (through its schema too: out of range, wrong types,
  unknown fields, an EQ band without its number), undoes, saves and loads the sections; a strip with everything off, and
  one whose EQ was on and went off, passes its audio bit-exactly; measured with `audio.analyze`, the pre gain, the phase
  (the negated input), the low and high cuts at their slopes, EQ bells, shelves and cuts and the EQ bypass, the gate's
  range, the compressor's reduction and makeup and the limiter's threshold change the output as they should; the gate
  and the compressor fade in and out over 5 ms when they switch; an EQ band or cut turned on from all-off glides in, and
  one turned on with new settings, or whose settings changed while it was off, comes in at them; the bands' Q, band 1 as
  a low cut, and the attack and release times of the dynamics; the pre section drives a plugin slot and the EQ lifts
  what comes out of it; the limiter's latency, and that the limiter delays its channel only while that latency counts
  its look-ahead; that a change takes effect at once, not glides, while the user setting `audio.eqTransition` is
  quick; that `engine::eqResponse` is what the bands and cuts do to sines from 50 Hz to 14 kHz; the gain reductions
  that `meter.get` returns for a channel and an output bus; and the fader adding the head-locked signal of its
  Ambisonics decoder's side-chain input on C, unturned and at the Head-Lock gain ([surround.md](surround.md)).
- `tests/stripmodules_tests.cpp`: the tube and the vintage compressor's ratios, gains, mix, overtones, character and
  punch; the automatic releases after a hit and a held sound and the automatic makeup; the detection filters and Listen;
  each module's side-chain, on, off and without a source; the standard limiter and the maximizer's modern mode; that the
  dynamics play the same in blocks of any size and as in their golden file `strip-dynamics.wav`; `channel.setSideChain`
  with a source before and after its fader, refused, undone, saved, and gone with its channel; the de-esser's band,
  reduction, automatic threshold, solo, diff and release; the
  envelope shaper's attack, its length, release and output; the overtones of tape and tube, the drive, two machines,
  auto gain and the filters; the maximizer's level, output, mix and soft clip, apart from the brickwall limiter's
  settings; their gain reductions; that they switch without a click and leave no trace when they are off; their golden
  file `strip-modules.wav`; the standard compressor's details; the tape machine's band, curve, HF adjust and solo; the
  modules' order, the fade into another one and a side-chain behind the limiter, and these in the golden file
  `strip-order.wav`; the gate's state; the order and the place among the inserts on a channel and a bus, saved and
  refused, and a frozen track's, with and without a pre-fader slot; outputs, direct routes and sends into a strip's
  side-chain, which stay with another instrument and can't become routes to an audio channel itself, a bus's sources, and the
  equalizer presets; their settings on a channel and a bus, checked, undone, saved and off in older projects;
  their parameters, link groups and a lane of a switch; and the strip presets.
- `tests/mixercontrols_ui_tests.cpp`: the modules' controls by their type, their lists, switches and knobs, the strip
  preset menu and the strip's Side-Chain Routing panel; a module dragged by its grip, the gate's LED, the equalizer's menu,
  the strip's place among the inserts, a frequency typed as a note and the routing lists' strips; the knobs' values in their tooltips and typed; the curve display's clicks, drags
  with and without modifiers and double clicks, that it follows other clients also during a drag, and its golden image
  `equalizer-curve.png`; and the gain reduction bars.
- `tests/busautomation_tests.cpp`: a bus's lanes: added, refused (twice, other targets, a track and a bus, no such bus,
  values out of range), listed, listed as targets, undone and redone, saved and loaded, and taken away with their bus;
  an output bus's pre gain lane steps the level of the sine it passes and the static value plays again with reading off,
  and a lane that reads takes over from the bus's setting; a lane that writes, and the bus's W, write `bus.set`'s
  changes at the cursor while playback runs, undone in one step, with W turning reading on and off punching out, and
  saved; deleting, filling gaps, copying and pasting its automation, also onto a track and back; Insert Silence, Delete
  Time, copying, pasting, moving and flattening a range with it; and its row's height, saved; and an output bus insert's
  parameter lanes, listed as targets, added, refused, kept when the plugin moves within the bus and removed when it
  leaves, written by `parameter.set` and the plugin's own editor, played sample-accurately behind the slots' latency,
  and saved and loaded with the project.
- Bus checks in `tests/channelstrip_tests.cpp` cover input and output section validation, atomic rejection, undo/redo,
  save/load and defaults in older files, and compare each processing core with the equivalent channel settings,
  including bit-exact bypass and the limiter's delay at two sample rates. `tests/mixer_tests.cpp` checks that bus pre
  gain glides over 5 ms without restarting on an unrelated graph rebuild. `tests/recording_tests.cpp` checks that two
  tracks sharing an input bus record its processed audio, without printing their own sections, also with device latency,
  and checks processed pre-record history. `tests/mixdown_tests.cpp` compares output-bus processing with channel
  processing in an exported file. `tests/mixerwindow_tests.cpp` checks section steps update the bus fader without full
  project reads; `tests/rtcheck_tests.cpp` exercises bus sections under the RT checker.
- `tests/parameter_tests.cpp`: the sections' parameters with their ranges, units and options, `parameter.set` and
  `channel.set` changing the same values, their groups, and none on a MIDI channel's or a VCA channel's, each refusal
  saying which.
- `tests/linkgroups_tests.cpp`: `parameter.set` passes the equalizer's and the dynamics' parameters on to the
  channel's link group, and not the pre section's.
- `tests/automation_tests.cpp`: at block sizes 64 and 100, a pre gain lane with steps and a ramp gives the expected gain
  on every sample and the static gain with reading off; the phase's lane is a step curve that switches at its point's
  sample; the limiter switch's lane plays it bypassed with its look-ahead and, once it switches it on, lowers loud
  samples with its gain instead of clamping them, and once it switches it off, plays the delayed input again bit for
  bit; section lanes check their ranges and targets, round-trip through the project file and are copied with the track.
  `tests/effects_tests.cpp` checks the bypassed limiter core itself: it only delays, and its gain is ready when the
  bypass ends; that an EQ band given the values it has glides on bit for bit as without them; and that in the quick
  transition a change applies at once. `tests/rtcheck_tests.cpp` plays section automation, the limiter's switch
  included, under the RT checker.
- `tests/mixerwindow_tests.cpp`: the setup pane shows the sections, which MIDI channels don't have; the toggles,
  knobs, the panner, pan bypass, the combined panner's knobs, a MIDI channel's MIDI pan and the slope and EQ type
  lists send `channel.set`; a mono channel routed into a mono group shows no panner, and shows it again on a stereo
  bus; and the controls show values set from the engine. A stereo channel's pan control menu chooses the balance or
  combined panner in the mixer and the channel settings window, checks the channel's mode, ignores choosing the mode
  it already has, and is not offered on mono channels.

- `tests/mixerwindow_tests.cpp`: input/output bus section controls send `bus.set`, follow external changes and undo,
  leave track settings untouched, and omit sends and panners. Bus Pre, EQ and Strip knob gestures each make one undo
  step, support undo/redo and issue no full project reads.
- `tests/inspector_tests.cpp`: the Pre, Equalizer and Strip sections in the inspector show, hide, reorder and change
  an audio channel's settings, keep gestures to one undo step, show external changes and undo, and are unavailable on
  MIDI and VCA channels.
