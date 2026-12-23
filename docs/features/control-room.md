# Control room and cue mixes

Control room monitoring (#191, reference manual pp. 520–532) and its cue mixes (#1865). This engine slice adds up to
eight cue mixes, their sends on every audio channel, their hardware outputs and their project persistence; the control
room UI and the mixer's cue send section come later.

## In the engine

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
  (centered by default) and `preFader` (false by default: after the fader). A send may be changed only for a slot that
  has a cue mix. MIDI and VCA channels have no cue sends. Lowering the project's maximum volume brings cue send levels
  above it down in the same undo step. Removing a cue mix clears its sends on every channel. Cue sends are document
  state: they undo with their channel, duplicate with it and save with the project.
- **Rendering** (pp. 522, 524). Each cue mix is an output bus node at the end of the render snapshot's busses that
  plays to its device ports, summed after the channels; it never feeds the main mix or a mixdown. Each cue send is a
  graph node (`cueSend`) that reads its channel's pre-fader tap before the fader (after the strip's sections) or its
  post-fader tap immediately after the fader and mute, before the channel panner and post-fader inserts. It applies its
  own balance panner for its cue mix's format, or the project's pan law on a mono channel, and its gain glides over one
  audio block, so switching it on or changing its level doesn't click. Post-fader sends follow the fader, mute and mute
  automation; pre-fader sends don't follow the mute button, unless the user setting `audio.mutePreSends` is on, and are
  silent while another channel's solo silences their channel or its track is disabled.
- **Persistence.** Cue mixes and channel cue sends are saved in GNUbase's extra entry in the project file (not in
  `project.xml`). Projects saved before this feature have none and load unchanged.

## Not yet

The control room itself (#191): monitor and phones channels, talkback, external inputs, downmix presets, inserts and
input gain and phase; the mixer's cue send section and the Audio Connections control room page (#1865's UI part); and cue
send automation.

## Checks

- `tests/cuemixes_tests.cpp`: eight cue mixes render on their own hardware outputs while the main mix stays the track
  alone; cue sends follow the fader or play before it, pan (including a mono channel with the pan law), switch off and
  keep playing while muted before the fader; `cue.add`, `cue.set`, `cue.remove` and `channel.set` `cueSends` validate,
  clamp, undo and round-trip in GNUbase's entry, and projects without cue mix data load unchanged;
  `audio.ports` lists cue mixes with their ports, users and missing ports, and `bus.remapPorts` re-routes a cue mix
  opened on a smaller device, which then plays, in one undo step.
- `tests/audioconnections_ui_tests.cpp`: the device port menu names cue mixes and follows their changes.
