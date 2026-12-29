# Channel settings window

One channel in a window of its own, with all its sections (#112, reference manual pp. 499-512), copying and pasting
channel settings (p. 461), and link groups that link the equalizers, the dynamics and the sends (p. 458). The sections
themselves are in [channel-strip.md](channel-strip.md) and [routing.md](routing.md), the mixer in
[mixer-window.md](mixer-window.md), link groups in [link-groups.md](link-groups.md).

## In the engine

-  **`channel.copySettings`** `{channel}` copies a channel's settings for `channel.pasteSettings`: the pre section, the
  equalizer, the strip, the sends and the inserts (the plugin slots, with their plugins' parameters and state as they
  are now, also what was changed in a hosted plugin's editor, and `preFaderSlots`). Not the fader, the pan, the
  buttons, the routing or the notes. It has a clipboard of its own, outside the project and its undo history
  (`src/engine/document/channelsettings.cpp`), like `automation.copy`'s; MIDI and VCA channels have no settings to copy.
- **`channel.pasteSettings`** `{channels}` gives each channel what was copied, in one undo step (Paste Channel
  Settings): the copy as it was when it was copied, whatever the source does since. A channel's inserts are replaced by
  copies of the copied ones, and the automation of the plugins it had goes with them, as with `plugin.remove`. A send
  keeps its destination only where the channel may send, so not to itself and never in a loop (`routingLoops`), and
  only in the project it was copied in, since ids start again in every project (`ProjectModel::openedRevision`);
  otherwise it keeps its other settings without a destination. It refuses MIDI and VCA channels, and pastes nothing
  before something was copied.
Pasted sends can keep group/effect child destinations in the same project ([routing.md](routing.md)); a child that feeds
back through its parent is dropped. `tests/bus_tests.cpp` covers preserving a child send and refusing it when pasted
onto its own parent.

- **Linking** (p. 458). A link group's `eq`, `dynamics` and `sends` (`linkGroup.add`, `linkGroup.set`) pass
  `channel.set`'s `eq`, `strip` and `sends` on to the group's other channels by as much as they moved, stopping at the
  parameters' ends, a switch as it is now (p. 460, without Abs), in the same undo step: only what changed, so a band or
  a send that wasn't touched stays each channel's own. A channel that can't take a change keeps its own: a MIDI
  channel, or a send that would go to itself or close a loop (`routingLoops`). As in the reference, `sends`,
  `routing` and `selection` are on by default — with a VCA fader, the sends and the routing; `eq` and `dynamics` are
  off. `linked` false changes only the channel. Files from before get `sends`, `routing` and `selection` on. The
  group's `routing` passes the `input` and `output` on as they are given, and its `inserts` the slots' settings at the
  slot level; see [link-groups.md](link-groups.md).

## In the app

The channel settings window (`resources/ui/channel-settings.rml`) is a docking window, `channelSettings`, whose main
zone has a `ui::Mixer` of the kind `MixerKind::ChannelSettings`: the mixer's strip for one track's channel, with its
sections side by side and the pre section, the Inserts section (the shared `ui::InsertRack` rack,
[plugin-slots.md](plugin-slots.md)), the equalizer, the strip, the sends and the fader shown by default (the pictures
and the notepad too with Set up Window Layout, which keeps the window's own layout in `ui.layout`). The sections scroll
when an open control panel is taller than the window.

```
.mixer.channel-settings
  .toolbar.mixer-toolbar
    #settings-previous, #settings-next   Go to Previous and Next Mixer Channel: the tracks' channels in the mixer's order; disabled at the ends
    textdisplay.settings-name            the channel's name, which a double click renames (mixer-window.md)
    #settings-output                     Go to Output: the name of the bus or channel it plays into; goes to a group or effect channel
    #settings-functions                  the Functions menu #settings-functions-menu
    #mixer-layout                        Set up Window Layout
  .mixer-channels
    .mixer-channel[sections=channel][channel=<id>][type=<type>]   the strip, as in the mixer
      .mixer-inserts[section=inserts]   Inserts: .mixer-inserts-header, contextmenu #mixer-chain-menu (FX chain
                                        presets), and the shared insert rack, with #mixer-effect-menu,
                                        #mixer-insert-menu and #mixer-preset-menu in the document
#settings-functions-menu
  menuitem[function=copy]     Copy Channel Settings: channel.copySettings; disabled for a MIDI or VCA channel
  menuitem[function=paste]    Paste Channel Settings: channel.pasteSettings onto the channel shown; disabled likewise
  menuitem[function=follow]   Follow Edit Buttons or Selection Changes, checked by default
```

- **Opening it** (p. 500): Edit Channel Settings, the `e` button (`button.mixer-edit`) on every track's strip in the
  mixers and beside the track's name in the inspector (`button.inspector-edit`), and the UI command
  `window.channelSettings` for the first selected track. Each selects the track in the track list and shows its channel
  (`AppUi::openChannelSettings`): a window that shows it already comes to the front, or else the first window that
  follows shows it; while none follows, another window opens (p. 499), as many as the user opens, each with its own
  Follow. The windows after the first open where the shell puts them, not where a workspace had them.
- **Following the selection** (pp. 499-500). While Follow is on, a window shows the first selected track's channel, and
  going to another channel in the window (previous, next, Go to Output) selects its track in the track list, so that
  the other windows that follow show it too. With Follow off, the window and the track list's selection go their own
  ways; turning Follow on shows the selected track's channel again.
- **Inserts** (pp. 503, 541-548). The audio channels' Inserts section is the shared `ui::InsertRack` rack the inspector
  and the mixer strips use, shown by default: the effect selector, control panels, bypass, deactivate, split row, slot
  context menu and pre-/post-fader divider send the same commands, and the window's own menus are `#mixer-effect-menu`,
  `#mixer-insert-menu`, `#mixer-preset-menu` and, on the section's header (`.mixer-inserts-header`), `#mixer-chain-menu`
  with the FX chain presets.
- **Direct Routing** (pp. 492-494). Audio channels' Direct Routing section (`.mixer-direct-routing`,
  [routing.md](routing.md)) is in the window too, hidden until Set up Window Layout shows it, its slot buttons and
  destination lists sending `channel.set` `directRouting` as in the mixer.
- **Cue Sends** (pp. 500, 511-512). The Cue Sends section (`.mixer-cue-sends`, [control-room.md](control-room.md)) has
  a send for every cue mix, and at its top Cue Sends Bypass (p. 512), a Bypass button (`channel.set` `cueSendsBypass`,
  with Q-Link to the other selected channels). It is hidden until Set up Window Layout shows it, unlike in the
  reference, whose window shows the cue sends with the sends: without cue mixes the section would be an empty column.
- **Add Effect Track to Send** (p. 554). The destination list of every send, in the mixers and in the window, ends with
  Add Effect Track to Send: it opens the add track dialog on the effect page in that window, with the track and the
  send (the document's `tracks`, `send` and `below` attributes), and the dialog's Add Track passes them to
  `track.add`: the new effect track goes below the track whose send it is. The list
  shows the send's destination again when the project comes back. While the add track dialog is open, also in another
  window, it comes to the front as it is instead, one dialog at a time: what was typed stays, and the send keeps its
  destination, which the window's test of Add Effect Track to Send checks too.

The send-slot context menu offers Move to Pre-Fader or Move to Post-Fader (p. 556) and Add Effect Track to Send (p.
554), as in both mixer views. `ui::Mixer` owns the menu and handles its actions in C++; its document needs no menu
declarations or script. The position is explicit even if another client changes it while the menu stays open. The effect
action uses the same dialog path as the destination list. Removing or rebuilding the source row or resetting the project
cancels a stale menu's actions. See [routing.md](routing.md).

## Not yet

The channel settings window's left and right zones and their layout as in the reference; the strip's pre- or post-insert
position (#113) and the output chain; Go to Last and Next Edited Channel, Search Channels, Go to
Input, Edit Instrument, track presets and the window's other functions; the equalizer's settings panel and
channel comparison (pp. 509-511); the details views of the strip's modules (pp. 505-508); the places of the
channel settings windows after the first in workspaces; the track list's own Edit Channel Settings button; the channels
of input and output busses; copying the first selected channel's settings from the mixer's Functions menu, which needs
channel selection in the mixer.

## Checks

- `tests/mixerwindow_tests.cpp` drives the send-slot menus in all three views at 1024x600 and 1024x684, in Debug and
  Release: explicit pre/post edits, undo, effect creation for the clicked send, a removed source and project reset. It
  also checks menu ownership and cleanup in a document without menu scripts or declarations.
- `tests/channelsettings_tests.cpp`: `channel.copySettings` and `channel.pasteSettings` copy the sections, the sends and
  copies of the inserts, not the fader, in one undo step, paste what was copied rather than what the source is now,
  remove the replaced plugins' automation lanes (`automationLane.removed` before `plugin.removed`), drop a send's
  destination that would go to the channel itself, close a loop through another channel or was copied in another
  project, bring a send's level down to the project's `maxVolume`, and refuse MIDI channels, unknown channels and
  pasting before a copy; link groups pass the equalizer's, the dynamics' and the sends' changes on by as much as they
  moved, not by default but for the sends, skip a send to the channel itself or one that would close a loop through
  another channel, take one undo step, and respect `linked` false. In the app: the mixer's `e` opens the window for its
  channel and selects the track; the sections it shows; a control sending `channel.set`; Direct Routing and Cue Sends
  shown with the layout setup; previous, next and Go to Output; following the track selection and not following it; with
  Follow off, the UI command and the mixer's `e` opening a second window, which follows, and bringing it to the front;
  the second window following `e` on the first one's channel, and the first one's next channel with Follow on again; a
  removed track; a closed second window; Copy and Paste Channel Settings, disabled for MIDI and VCA channels; Add Effect
  Track to Send through the add track dialog, below the track whose send it is; the inspector's `e`; the fader, an EQ
  gain, a dynamics threshold and a send level dragged while the engine answers late, which follow the mouse and take one
  undo step each (#716); and a send knob's Ctrl-click value, which follows the default send level also while the knob is
  ahead of the engine. The window, its toolbar, its strip with Direct Routing and Cue Sends shown, its Set up Window
  Layout pane and its Functions menu are audited in pseudo mode.
- `tests/inserts_ui_tests.cpp` checks the Inserts section in the channel settings window: shown by default, its sixteen
  rows, the effect selector and control panel, a loaded slot's effect replaced in one undo step, the mixer's rack
  matching it, and the pseudo-localization audit of the rack and its menus.
- `tests/linkgroups_tests.cpp`: the link group's JSON with `eq`, `dynamics` and `sends`.
