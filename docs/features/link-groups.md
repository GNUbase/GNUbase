# Link groups and VCA faders

Linked channels and the VCA faders that control them (#110, reference manual pp. 153–154, 457–461, 515–519). The
fader itself is in [mixer.md](mixer.md), mute, solo and listen in [solo-mute-listen.md](solo-mute-listen.md).

## In the engine

- **VCA tracks** (`track.add` `type` `vca`, p. 153) have a channel without audio, input or output (`format`
  `none`, not in the render snapshot or the processing graph): a fader (`volume`), mute, solo, solo defeat, listen,
  monitor and record enable, and an automation lane for its volume (`parameter.list` lists only that). New ones are
  called VCA 01, VCA 02 and so on. With `tracks` (Add VCA Track to Selected Tracks, p. 517), the tracks' channels go
  into a new link group that the new VCA fader controls, in the same undo step; tracks without a channel, such as
  folders without a group channel, are left out. The group links only the sends and the routing, as a group with a
  VCA fader does, so not the selection, which the reference turns off for such a group (p. 517). `projectFolder`
  puts it into the project's VCA folder (Add to Project 'VCA' Folder, p. 154), as it does group and effect tracks
  into theirs ([routing.md](routing.md)).
- **Link groups** (`Project::linkGroups`, `LinkGroup` in `src/engine/document/document.h`, in `project.get` as
  `linkGroups`): a name, the linked `channels`, what they link and the `vca` that controls them, 0 for none. A channel
  is in one group at most and a VCA fader controls one group at most: a group that takes a channel or a VCA fader
  takes it from the group it was in. `linkGroup.add` (unless named, Link Group N with N one more than the number
  of groups, or the next number no group's name has; at least one channel), `linkGroup.set` and `linkGroup.remove`
  (unlink; a VCA fader that controlled the group stays) are undo steps; removing a track takes its channel out of
  its group, as do turning a folder's group channel off (`track.set` `groupChannel` false) and Remove Empty Tracks
  (`track.removeEmpty`), and a VCA track that goes leaves its group without one, which links the volume again
  (p. 518). A group whose last channel goes, to another group or with its track, goes too (`linkGroup.removed`), as
  linking needs a channel; its VCA fader stays and controls nothing.
- **What a group links** (p. 458), on by default: `volume`, `sends`, `routing` and `selection`. `volume` moves the other
  channels' faders by as much as one moved, stopping at their ends; a level below -60 dB, silence too, counts as
  -60 dB in that (`linkedLevelMove`, also for send levels), so a fader pulled down to silence and back leaves the others
  at their offsets, and one step out of silence isn't a move of 84 dB (#2916); `pan` likewise (both through
  `followLinkedMove` in `src/engine/document/document.cpp`, so the rules can't drift apart); `mute` passes mute, solo,
  solo defeat and listen
  on as they are, `record` record enable and monitor. `eq`, `dynamics` (the strip) and `sends` pass the changes of those
  sections on by as much as they moved (a send's pan, panLeft and panRight too), stopping at the parameters' ends, a
  switch as it is now (p. 460, without Abs): `channel.set`'s `eq`, `strip` and `sends` and `parameter.set`'s section
  parameters and send levels alike ([channel-settings.md](channel-settings.md), [parameters.md](parameters.md)); the pre
  section isn't linked, nor an instrument's or a MIDI effect's. `inserts` passes a slot's settings on to the same slot
  of the other channels, whatever plugin is in it; the other slots are unaffected (p. 460): `plugin.set` passes only the
  switches the command was given, and a plugin's parameter through `parameter.set` goes on by as much as it moved,
  stopping at its ends, a stepped parameter as it is now. It counts from what the linked plugin has, also a value that
  it changed itself, and the plugin gets the new one. `automation` passes an automation lane's read/write state on
  to the linked channels' lanes for the same target (`automationLane.set` and `automationLane.add`). `routing` passes
  the input, the output and the direct routing (Summing Mode, destinations and activations, [routing.md](routing.md)) on
  as they are given, to each channel that can take them: the input takes every source an audio track can record, an
  input bus, an output bus, a group or an effect channel ([routing.md](routing.md), reference manual pp. 472-473); a
  MIDI channel keeps its own when its output must be an instrument's, and an input or output that would close a loop is
  left out, as a send to itself is. `selection` is the flag the views read when a channel gets selected (p. 460).
  `channel.set`, `parameter.set`, `plugin.set` and `automationLane.set` do it in the same undo step, announcing each
  channel, slot or lane; with `linked` false they change only the channel, as the mixer's Sus does (p. 460). Exclusive
  solo leaves the channels the solo went to soloed. `channel.set` with `absolute` (the mixer's Abs, p. 460) passes the
  fader, the pan, the equalizer's and dynamics' values and the send levels on as they are now instead of by as much as
  they moved; its `quickLink` (Q-Link, p. 461) lists channels that take its changes too, with the channels linked to
  them, as if one group linked everything, also while `linked` is false. They also take the changes no group links: the
  pre section's values by as much as they moved and its switches as they are, the combined panner's `panLeft` and
  `panRight` by as much as they moved and its `panBypass`, a MIDI channel's `midiPan` by as much as it moved, and the
  cue sends' levels and pans by as much as they moved and their switches as they are
  ([control-room.md](control-room.md)); with `absolute` every value as it is now. `parameter.set` and `quickControl.set`
  take `absolute` and `quickLink` alike (the plugins' parameters and the quick controls): with `absolute` the linked
  channels, and a plugin's parameter in the same slot of theirs, take the value as given; the channels of `quickLink`
  take the change with the channels linked to them, also the pre section's parameters and the combined panner's sides.
  `channel.set`'s and `parameter.set`'s `from` gives the values that a move counts from in place of the channel's static
  ones: what the control showed, such as what its automation plays (#2874).
- **VCA faders** (pp. 515–519). A group with a VCA fader doesn't link the volume, and only the `sends` and the `routing`
  stay on: giving it one turns the other links the group had off and refuses the ones given in the same call, as the
  volume is (p. 458), taking it away turns `volume` back on (p. 518), and `volume` with a VCA fader is refused. The VCA
  fader's buttons go on
  to the group's channels, those that have them (a MIDI channel has no listen). Its volume adds to the channels' in
  dB without changing their faders: a channel at -6 dB under a VCA fader at +3 dB plays at -3 dB (p. 515).
  **Nested VCA faders** (p. 518): a VCA fader can be in a group that another one controls, whose volume and buttons
  then reach the channels of both; a VCA fader in the group it controls, or one that would control itself through
  others, is refused.
- **Automation** (p. 519): the render snapshot (`applyVcaFaders` in `src/engine/document/rendersnapshot.cpp`)
  multiplies each channel's volume, static or automated, by the gains of the VCA faders that control it, static or
  automated, so their curves combine and play through the channel's fader as its own do, sample-accurately. Where
  only one of the curves moves, the product is that curve's segment scaled; where several move at once, straight
  pieces between their products every 256 frames (`g_productInterval`). The channels' own automation stays as it is.
  Gaps in either curve (virgin territory and terminators, docs/features/virgin-territory.md) play that fader's
  static volume. `automationLane.combined` gives a track the curve its channel plays so, through all the VCA faders
  that control it (`volumeWithVca`), in the track's time base and in dB: empty when none does, none of the curves
  moves, or the channel is a MIDI channel, which has no volume.
- **Combine Automation of VCA and Linked Channels** (`linkGroup.combineAutomation`, p. 516) moves a group's VCA
  fader into its channels, which then play as before: each channel with a volume (not a MIDI channel, but a nested
  VCA fader) adds the VCA fader's static volume to its fader, which its gaps then play, and if it or the VCA fader
  has volume automation that plays, its volume lane (added if it has none, and read on) takes their product
  (`volumeWithVca` in `src/engine/document/rendersnapshot.cpp`, the curve the render snapshot plays, in dB and the
  track's time base) in place of its own curve: the channel's gaps are filled, and where both curves move at once
  the combined curve has straight pieces every 256 frames, as the reference's linear ramps of varying resolution
  (p. 516). The VCA fader is then at 0 dB and its volume lane has no points, its static value line. One undo step;
  a group without a VCA fader is refused.
- **Keeping the combined automation** (pp. 461, 516, 518): `linkGroup.add`, `linkGroup.set` and `linkGroup.remove`
  with `keepAutomation` let the channels that the change takes from the VCA fader controlling them (they leave its
  group, or the group loses it or goes) keep playing as they did: each takes in the VCA faders it loses, nested ones
  too, as Combine Automation does (`combineInto` in `src/engine/document/linkgroups.cpp`), and those faders stay as
  they are. A channel whose own VCA fader still controls it takes nothing: a nested VCA fader that leaves its group
  takes the one above in, and the channel plays that through it. Without `keepAutomation` they go back to their own.
- **A new VCA fader** (p. 517): `linkGroup.add` and `linkGroup.set` with `newVca` add a VCA track (`track.add`) that
  controls the group, in the same undo step; `newVca` with `vca` is refused.
- **Meter** (p. 516): a VCA fader's meter shows the summed level of the audio channels it controls, also through
  nested VCA faders. The render snapshot lists them (`RenderSnapshot::vcas`), and the graph gets a node per VCA fader
  with channels (`graph::NodeKind::VcaMeter`, in the main mix's format) that sums their outputs after their faders and
  goes nowhere: its processor measures the sum in the VCA channel's `ChannelState`, as a channel strip measures its
  output ([metering.md](metering.md)). `meter.get` and the mixer read it as any channel's meter.
- **DAWproject**: a VCA track is a track with `contentType` `automation` and a channel with `role` `vca` and its
  `Volume`; link groups, which DAWproject doesn't have, go into GNUbase's extra entry, with all their flags. A file's
  link groups lose
  channels that are gone or already in a group, and VCA faders that aren't VCA tracks' channels, control another
  group or would control themselves (in the group they control, or through others: the first group of such a loop
  loses its VCA fader); a group that loses its VCA fader links the volume again, as when its VCA track goes, and
  groups left without channels go. Files from before the `inserts`, `automation`, `routing` and `selection` flags get
  `routing` and `selection` on, like new groups. Another application's VCA channel keeps its fader, mute and solo; its
  pan, sends and destination are left out, as a VCA channel can't have them, and so are the audio channels, input,
  output, pan, sends and slots of a VCA channel in a hand-edited GNUbase entry.

## In the UI

- The mixer's strips (`ui::Mixer`) have the display line (`textdisplay.mixer-link`, p. 458) under the name while the
  project has a link group (`.mixer-channels.link-groups`): the number and name of the channel's link group, empty for
  none. A click opens its menu (`#mixer-link-menu`, p. 459), filled for the channel as it opens: Unlink Selected
  Channels (`linkGroup.remove` of the line's group), Edit Link Group
  Settings (below), Included in Link Group with None and the groups, which moves the channel into the group chosen with
  `linkGroup.set` `channels` or takes it out of its group (pp. 460-461; a group goes with its last channel), and Linked
  Channels, the names of the group's channels. A double click types the group's name, which `linkGroup.set` `name`
  takes; the number the field starts with is left out. A double click with a modifier key (Ctrl, Cmd, Alt or Shift)
  opens the Link Group Settings dialog instead.
- The mixer's toolbar has the link group options (p. 460) for the selected channels (busses aren't linked): Link
  (`#mixer-link-channels`, off while nothing is selected) unlinks the group of the first selected channel that is in
  one (`linkGroup.remove`), or else opens the Link Group Settings dialog for a new group of them; Edit Link Group
  Settings (`#mixer-link-settings`, off unless a selected channel is in a group or controls one as a VCA fader) opens
  it for that group, for a VCA fader the one it controls before the one it is in (nested, p. 518); Sus
  (`#mixer-link-suspend`, `.checked` while on), or Alt held at the press, makes the strips' changes, which go out as
  `channel.set` (the fader, the pan, the sections, the sends, the buttons and the routing), change their channel alone
  with `linked` false (an Alt-click on Solo stays solo defeat, p. 466); Abs (`#mixer-link-absolute`) sends them with
  `absolute`; and Q-Link (`#mixer-link-quick`, p. 461), or Shift+Alt held at the press, sends a selected channel's
  changes with the other selected channels as `quickLink`, and pressing a selected channel's controls then keeps the
  selection. Shift+Alt on a routing list routes the selection itself (routing.md), without `quickLink`. A strip's
  context menu has Link Selected Channels, which opens the dialog for a new group of the selected channels, and Add
  VCA Track to Selected Tracks (p. 517), `track.add` `vca` with their `tracks`.
- Selecting a channel in the mixer selects the channels of its group too, and taking it out of the selection takes
  them out, while the group links the `selection` (p. 460); a Shift-click range takes along the groups of every
  channel in it.
- The **Link Group Settings dialog** (`resources/ui/link-group-settings.rml`, pp. 457-458) for the line's group shows
  its name, Use VCA Fader with Select VCA Fader (the VCA faders not in the group) and what it links: Volume, Pan, EQ,
  Dynamics, Sends, Inserts, Mute/Solo/Listen, Automation Read/Write, Routing, Selection and Record Enable/Monitor. Use
  VCA Fader turns the links but the sends and the routing off and disables them, as a group with a VCA fader only links
  those (p. 458), and turning it off again turns Volume back on (p. 517). Select VCA Fader ends with New VCA Fader,
  which OK sends as `newVca` (p. 517). OK sends one `linkGroup.set` with what the dialog shows, Cancel and Escape
  nothing. For a new group it starts without a name, which the engine then gives,
  and with Volume, Sends, Routing and Selection on (p. 458), and OK sends `linkGroup.add` with the channels.
- A VCA strip (`type` `vca`) has a fader with its meter, M, S and L, and instead of the panner a drop-down
  list `.mixer-vca-group` (VCA Channel Controls Link Group, p. 515) with None and the link groups, which sends
  `linkGroup.set`. Beside it, the VCA fader's pop-up menu `.mixer-vca-menu` (p. 516) has Edit Link Group Settings,
  which opens the Link Group Settings dialog for the group the VCA fader controls (off while it controls none),
  Combine Automation of VCA and Linked Channels (`linkGroup.combineAutomation`, off likewise), and Linked Channels,
  the names of that group's channels. The channel type filter has VCA Channels.
- A change that takes channels from their VCA fader asks first whether they keep the combined automation
  (`resources/ui/link-group-automation.rml`, pp. 461, 516, 518): None or another group on a channel's display line
  and Unlink Selected Channels or the toolbar's Link on a linked channel while its group has a VCA fader, None or
  another group in a VCA strip's drop-down list while it controls one, and OK in the Link Group Settings dialog with
  Use VCA Fader off or another VCA fader. Keep sends the change with `keepAutomation`, Revert without it, and Cancel
  nothing.
- A channel's volume automation track (`curve.combined-curve`, [automation-tracks.md](automation-tracks.md)) shows the
  curve the channel plays through the VCA faders that control it beside its own (p. 519): the VCA fader's curve moved
  by the channel's fader while the channel has no automation, which it shows also without a lane, and both combined
  while it has. The event display asks for `automationLane.combined` of the tracks whose automation tracks show while
  a VCA fader controls their channel, whenever the project or a channel changes.
- A right click in the mixer's fader section opens its context menu with Add VCA Track (p. 516), which adds a VCA
  track that controls no group with `track.add`.
- The add track dialog has a VCA page with Add to Project 'VCA' Folder, the name and the count (p. 154). The track
  list's context menu has VCA Track to Selected Tracks (`track.addVcaToSelected`), which opens it for the selected
  tracks ([add-track.md](add-track.md)). The inspector shows a VCA track's fader,
  mute, solo, record and monitor, without routing, pan or inserts.

## Not yet

VCA mute automation. The mixer's Abs and Q-Link reach only its own changes, which go out as `channel.set`: the plugin
panels and the quick controls in the inspector send `parameter.set` without them.

## Checks

- `tests/linkgroups_tests.cpp`: linked channels pass the fader and the pan on relatively and the buttons as they are,
  `linked` false, exclusive solo, one undo step; with `absolute` the fader, the pan, an equalizer gain and a send level
  as given; `quickLink` channels outside any group taking a change relatively, or as given with `absolute` and also with
  `linked` false, in one undo step, and refused for an unknown channel; `quickLink` channels taking the pre section, the
  combined panner and the MIDI pan, which a group doesn't pass on, and taking their own group mates along;
  `parameter.set` passing on what the group links and not what it doesn't, and taking `absolute` and `quickLink` as
  `quickControl.set` does, a plugin's parameter and the pre section too; a channel moving between groups, removing
  tracks and unlinking; refusals. The group's JSON with the links that are on by default (`volume`, `sends`, `routing`
  and `selection`, p. 458); the routing passing the output on as it is given and the input on to every source an audio
  track can record, a MIDI channel keeping its own, a linked channel whose input or output would close a loop keeping
  its own while the others take the change, `linked` false; the inserts at the slot level: one slot's bypass and active
  going on to the same slot of the others, only the switch the command was given, other slots unaffected, and a plugin
  parameter going on by as much as it moved with its end, a different plugin's slot keeping its parameter; the
  automation read/write going on to the linked channels' lanes for the same target; the equalizer's, the dynamics' and
  the send levels' changes going on by as much as they moved, stopping at their ends, switches as they are now, the pre
  section not linked; a group with a VCA fader linking only the sends and the routing, refusing the other links given
  while it has one, and the volume link coming back when it loses the fader. VCA tracks' channels and their parameter; a
  VCA fader turns off the volume link, passes its buttons on through a nested VCA fader in one undo step, refuses loops,
  leaves the group it controlled for another one; removing a VCA track turns the volume link back on; groups without
  channels go, also when a folder's group channel goes or `track.removeEmpty` removes their tracks; default names stay
  unique; a VCA track for tracks controlling a new group of their channels, in the project's VCA folder, in one undo
  step; saving and loading, the new flags too. Rendered through the dummy device: the reference manual's nested example
  (-3, -10 and +4 dB play at -9 dB), a VCA ramp over a static channel fader exactly, and a VCA ramp over the channel's
  own ramp within 0.001, each also after Combine Automation of VCA and Linked Channels, which writes the combined curve
  and resets the VCA fader in one undo step, moves a channel's own curve by a static VCA fader and leaves a silent
  channel silent; a VCA fader's meter 6 dB above its two equal channels', also through a nested VCA fader, and none for
  a VCA fader without channels. With `keepAutomation`, a channel leaving the group, moving into another one, or the
  group losing its VCA fader or going, keeping the combined curve and fader, the VCA fader its own, in one undo step,
  and without it their own; a channel leaving nested VCA faders taking in both, a nested one leaving only the one above;
  `newVca` adding a VCA track that controls a new or an existing group in one undo step, refused with `vca`.
  `automationLane.combined`: a channel without automation through nested VCA faders, one with its own, a nested VCA
  fader through the one above, none for a free or a MIDI channel, a query that changes nothing.
- `tests/automationtracks_tests.cpp`: an unadded volume automation track showing the VCA fader's curve, moved by the
  channel's fader, and nothing once the channel is unlinked.
- `tests/mixerwindow_tests.cpp`: a VCA strip's fader, meter and buttons, its group drop-down list and the display line;
  the display line's menu moving a channel into another group, out of its group and into one again, its own group
  checked and picking it again sending nothing, Linked Channels and Unlink Selected Channels, renaming a group by a
  double click, and no display line without a group; the Link Group Settings dialog from the menu and from a double
  click with Ctrl, showing the group's settings including Inserts, Automation Read/Write, Routing and Selection, Use VCA
  Fader turning the links but the sends and the routing off, OK sending the settings and Cancel nothing; None on the
  display line and in the VCA strip's list asking whether the channels keep the combined automation, Keep, Revert and
  Cancel, the toolbar's Link on a linked channel asking too, and the dialog's New VCA Fader adding one; the VCA
  fader's pop-up menu with Edit Link Group Settings and Combine Automation off without a group, and with one Linked
  Channels, the group's dialog and Combine Automation passing the VCA fader's volume on; Add VCA Track in the fader
  section's context menu; the toolbar's Link opening the dialog for the selected channels with the default links and OK
  linking them, Edit Link Group Settings for their group and Link again unlinking it; selecting a channel selecting its
  group while the group links the selection, also out of it; a Shift-click range keeping a group mate of a channel in
  it; a strip's context menu's Link Selected Channels and Add VCA Track to Selected Tracks; Sus keeping the fader, the
  mute and Shift-Alt routing of the selection to their channels; an Alt-click changing the channel alone, Abs passing a
  fader drag on as given, Q-Link and Shift+Alt passing a selected channel's mute on to the other selected channel,
  outside its group, and on to that channel's group mate, and keeping the selection; Edit Link Group Settings for a
  selected nested VCA fader opening the group it controls.
- `tests/dawproject_tests.cpp`: VCA fader loops in a file are left out; groups whose VCA fader is an audio channel, a
  channel that isn't there or one that controls an earlier group lose it and link the volume again; another
  application's VCA channel loses its pan, sends and destination, and one in a hand-edited GNUbase entry its audio
  channels, routing, pan, sends and slots; a project with a VCA track's volume automation loads from GNUbase's
  entry, link groups and all.
