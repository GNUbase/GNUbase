# Control room and cue mixes

Control room monitoring (#191, reference manual pp. 520–532) and its cue mixes (#1865): up to eight cue mixes, twice
the reference's four (p. 522), with a send from every audio channel, hardware outputs of their own, project persistence,
the Control Room page of Audio Connections and the mixer's Cue Sends section. The control room itself comes with #191.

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
  above it down in the same undo step. Q-Link (`quickLink`, p. 461) passes cue sends on, levels and pans by as much as
  they moved and the switches as they are, or everything as given with `absolute`; no link group links them. Removing a
  cue mix clears its sends on every channel. Cue sends are document state: they undo with their channel, duplicate with
  it and save with the project.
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

## In the app

- **Control Room page** (p. 40). The Control Room tab of Audio Connections (`#connections-cues`,
  `resources/ui/audio-connections.rml`) lists the cue mixes (`.connection-cue[cue=<slot>]`), each with its name
  (committed with Return), its format (mono or stereo, p. 522), a device port per channel and Remove. Add Cue Mix
  (`#connections-add-cue`) adds a stereo one without ports, and is disabled while there are eight. Everything sends
  `cue.add`, `cue.set` and `cue.remove`, one undo step each. The other channel types and presets belong to #191. A cue
  mix can use a device port that a bus or another cue mix uses, and they add up there, as busses that share a port do
  ([busses.md](busses.md)); the reference doesn't let a control room channel share a port with a bus (p. 520).
- **Cue Sends section** (pp. 492, 512). The mixer windows' strips and the channel settings window have the section
  `cueSends`, hidden until Set up Window Layout shows it; the project window's mixer has none, as in the reference. An
  audio channel's section has a row for every cue mix, by slot (`[cue=<slot>]`): the slot's number switches the send on
  and off, then the cue mix's name, Pre (pre-fader), the level, up to the project's maximum volume, and the pan, which
  is disabled where a mono channel plays into a mono cue mix, and for every cue mix on a channel wider than stereo, such
  as 5.1. Ctrl-click sets the level to 0 dB and the pan to the center. A row comes and goes with its cue mix. In a
  narrow strip, also one of the default width, a row has two lines: the switch and the name, and below them Pre, the
  level and the pan. The controls send `channel.set` `cueSends`, a drag as one undo step, with the toolbar's Abs and
  Q-Link. The section has room for four such rows, or for eight on one line in a wide strip, and scrolls to the others.

## Not yet

The control room itself (#191): monitor and phones channels, talkback, external inputs, downmix presets, inserts and
input gain and phase, device ports that its channels don't share with busses (p. 520), a cue channel's source selectors,
level, talkback and click (p. 524), and the cue mix context menu, which copies the mix's levels and pans to the cue
sends of the selected channels (pp. 530–532); the Functions menu's Control Room Cue Channels (p. 462); the channel's Cue
Sends Bypass (p. 512); and cue send automation.

## Checks

- `tests/cuemixes_tests.cpp`: eight cue mixes render on their own hardware outputs while the main mix stays the track
  alone; cue sends follow the fader or play before it, pan (including a mono channel with the pan law), switch off and
  keep playing while muted before the fader; `cue.add`, `cue.set`, `cue.remove` and `channel.set` `cueSends` validate,
  clamp, undo and round-trip in GNUbase's entry, and projects without cue mix data load unchanged;
  `audio.ports` lists cue mixes with their ports, users and missing ports, and `bus.remapPorts` re-routes a cue mix
  opened on a smaller device, which then plays, in one undo step.
- `tests/linkgroups_tests.cpp`: `quickLink` passes cue sends on relatively, or as given with `absolute`, skips MIDI
  channels, and a link group with `sends` doesn't.
- `tests/audioconnections_ui_tests.cpp`: the device port menu names cue mixes and follows their changes; the Control
  Room page adds, renames, formats, connects, collapses and removes cue mixes, up to eight, and leaves a new one without
  ports. `tests/localizeddialogs_ui_tests.cpp` audits the page in pseudo mode.
- `tests/mixerwindow_tests.cpp`: the Cue Sends section shows eight cue mixes by name on an audio channel, none on a MIDI
  channel, a bus or in the project window's mixer; its controls change the last one's send; another client's values,
  names, maximum volume, removal and undo show; the pan is disabled from mono to mono; at the default
  strip width a cue send takes two lines and four show.
  `tests/channelsettings_tests.cpp`: the section in the channel settings window.
