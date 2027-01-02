# Routing and sends

Where a channel's audio goes besides its output (#108, reference manual pp. 35–53, 149–152, 492–494, 541–557): sends to
group and effect channels, before or after the fader, direct routing after the fader, panner and post-fader slots, and
routing that never closes a loop. Outputs and groups are in [busses.md](busses.md) and
[folder-tracks.md](folder-tracks.md), the fader in [mixer.md](mixer.md).

## In the engine

- **Sends** (pp. 552–557). Every audio channel (audio, instrument, group and effect channels, folders' group
  channels) has sixteen sends (the reference manual has eight, p. 542; GNUbase has sixteen, #1864), `Channel::sends` in
  `src/engine/document/document.h`, in `project.get` as its `sends` array; MIDI channels have none
  (an empty array). Each has a `destination` (a group or effect channel, 0 for none), `on`, a `level` in dB
  from -144 (silence) to the project's maximum volume, and `preFader`. A send starts off, at 0 dB, after the fader
  and without a destination, as in the reference, where a send is switched on after choosing its destination
  (p. 555). Projects from before sixteen sends have eight: they load unchanged, the new sends empty.
- **`channel.set` `sends`** changes them: a list of objects, each with its `send` number (1 to 16) and only what it
  changes, like the equalizer's bands. The level stops at its ends, like the fader; a lower maximum volume
  (`project.set` `maxVolume`) brings send levels above it down in the same undo step. Every change is an undo step.
- **Send panners** (pp. 556–557). Each send has pan (-1 to 1, center 0), panner (balance or combined), panLeft and
  panRight (-1 to 1, initially -1 and 1) and linkPan (initially false). A send whose destination is wider than stereo
  has the surround panner instead of the stereo one: its left-right position is the send's `pan`, and its own `surround`
  object holds the other settings (front, height, width, rotation, centerDistribution, the divergences, lfe, sourceSize
  and fieldSize) as a channel's does ([surround.md](surround.md)); a send starts at the front center, which places a
  mono send on C and a stereo one on L and R. channel.set sends changes these fields; project.get leaves `surround` out
  while they are their defaults. Its `speakerStates` solo, mute and disable the destination's speakers (p. 829). A
  linked send follows the channel's pan values, stereo panner mode, surround settings, speaker states and bypass,
  including their automation; its own settings, including its surround settings, are retained for unlinking. Setting
  pan, panLeft, panRight, panner, surround or speakerStates while the send remains linked fails with a clear error:
  unlink first. A link group that links the sends passes a send's pan, panLeft and panRight on by as much as they
  moved, stopping at -1 and 1, or with `absolute` as they are now (p. 460), and its panner, linkPan, surround settings
  and speaker states as they are (a send that follows its channel's pan, as the command leaves it, takes no pan edit
  and keeps its settings);
  the send's level, On and position keep going on as before ([link-groups.md](link-groups.md)). Send pan edits never
  change the dry channel. Native projects, frozen channel state and mixer snapshots preserve the settings; standard XML
  exports normalized send Pan with the effective channel pan when linked, centered when that panner is bypassed. XML
  imports send Pan unlinked, or centered if absent; link state and combined left/right settings stay in the native
  entry. The Audio preferences page exposes Activate Link Panners for New Tracks (audio.linkSendPanners, initially
  false): it defaults all sixteen links of new audio, instrument, group and effect tracks without changing existing
  tracks. Older native files without send pan fields load post-fader sends linked, retaining their channel pan, and
  pre-fader sends unlinked.
- **Outputs to effect channels.** A channel's output can be an output bus, a group channel or an effect channel
  (`channel.set` `output`), so an effect channel can play into another one, as in the reference (p. 553); DAWproject
  files keep such outputs.
- **Side-chain inputs** (#74, pp. 559, 996–997). An output, a direct routing slot and a send can also go to a plugin's
  side-chain input: the `destination` is the plugin's slot id, or for a hosted plugin instrument its channel's id, and
  `sideChainInput` (`outputSideChainInput` for the output) chooses one of several inputs, the first by default. With
  its output there, a channel plays completely through the plugin and isn't heard dry
  ([plugin-slots.md](plugin-slots.md#routes-to-a-side-chain-input-74)).
- **Direct routing** (pp. 492–494). Every audio channel (audio, instrument, group and effect channels, folders' group
  channels) has eight direct routing slots after the fader, panner and post-fader slots, `Channel::directRouting` in
  `src/engine/document/document.h`, in `project.get` as `directRouting`: `summing` and `routes`, eight
  `{destination, active}`. Slot 1 mirrors the channel's `output`; slots 2 to 8 take an output bus, a group or effect
  channel or child, 0 for none. Slot 1 is active by default. Without summing, activating a slot switches to it; with
  summing, all active slots play together. Clearing the active destination deactivates it, and unless summing the first
  slot plays again. A slot refuses a destination another slot of the same channel already uses (slot 1's output
  included), with an error naming the slots; `channel.set` `directRouting` changes only what it gives: `summing` and
  `routes` items with `slot` (1 to 8), `destination` (slot 1 sets the channel's `output`) and `active`; an active slot
  needs a destination, and MIDI and VCA channels have none. Slot 1's destination defines the channel's width while it is
  inactive too. Every configured direct destination counts in feedback prevention, on or off, and a destination that
  goes is cleared from the routes of the channels that played or sent to it; duplicating a track copies the routes to
  the copies of their destinations. Standard DAWproject XML carries the main output; GNUbase's entry keeps the routes
  exactly. A project read from a file keeps the first slot that uses a destination and drops the later ones with a
  warning. **Several channels at once** (pp. 492-493): `channel.set` `directRouting` goes on to the channels of
  `quickLink` and, unless `linked` is false, to the channels of a link group that links the routing (p. 458), exactly as
  it is given: Summing Mode, destinations, activations. Each channel takes it as `channel.set` would, in the same undo
  step; one that can't, such as a MIDI channel, one without a destination in the slot to activate, or one where the
  destination would loop or repeat another slot's, keeps its own routing.
- **Output-bus direct routing** (pp. 492–494). An output bus ends project routing: its slots select hardware port
  mappings, never other project busses or channels. Slot 1 mirrors its existing `ports` and format and defines its
  channel width. Slots 2–8 carry that signal after the bus's processing and fader, converted to each slot's hardware
  format. `bus.set` accepts `directRouting`, with `summing` and partial `routes` items (`slot`, `format`, `ports`,
  `active`). Activating a slot switches to it unless summing is on; then several slots play together. Leaving summing
  keeps the lowest active slot, falling back to slot 1 if none. Clearing an extra slot's `ports` with `[]` deactivates
  it; slot 1's `[]` restores automatic device ports. Input and child busses have no direct slots. Native projects, bus
  presets and the last used bus configuration preserve these mappings and switches. Missing ports remain silent and are
  reported by `audio.ports`; `bus.remapPorts` includes every slot. Hardware direct monitoring falls back to the graph
  when the destination bus switches or sums hardware routes. Listen, audition and the test signal follow every active
  hardware mapping, converted to its format. The main and loudness meters measure the first active slot in slot order,
  rather than counting the same mix once per speaker set. Hardware mappings may overlap or be identical and are not
  refused. In Summing Mode, every active slot adds its signal to the assigned hardware ports: two slots on the same port
  sum there (about +6.02 dB for equal signals). Channel destinations remain unique.
- **Group/effect child destinations** (p. 43). `bus.add` accepts a group/effect channel id as `parent` and an optional
  `parentChannels` mapping, as for input/output children. Outputs and sends route to the child's id. The graph maps the
  child into the parent's first processing node, preserving its inserts and fader. Solo follows the parent through this
  mapped edge. A send stores its child's id as its destination, so changing between children of the same parent fades
  out the old mapping and into the new one. Project files keep the exact children and routes; their standard XML falls
  back to the parent channel. Invalid mapped parents or indices are refused on load, and an output that feeds back
  through its child's parent is disconnected. `channel.set` refuses a parent format or channel-count change that
  invalidates a child's size or mapped indices, leaving the project unchanged. Compatible changes keep the mappings and
  can be undone and saved normally. See [busses.md](busses.md).
- **Recording a downmix** (pp. 472–473). An audio track's `input` can also be an output bus, a group channel or an
  effect channel, a folder's group channel included, so that the track records what they play: a downmix of the tracks
  routed to a group, say, which then plays through the track's own strip. Recording an input bus is as before. A track
  plays what its input brings only while it monitors or is record-enabled, as with an input bus, and the audio of a
  channel that would come back to the track is refused with "would make a loop", as for outputs and sends; a command
  that changes an input and an output is checked as it leaves both. A project read from a file drops an input that
  isn't one of those or would close a loop.
- **One channel of an input bus** (p. 472, #2912). A mono audio track can take a single channel of a stereo or surround
  input bus, such as the microphone in the right input of "Stereo In": `channel.set` and `track.add` `inputChannel`,
  counted from 0 in the bus's `speakers`, or null for the whole bus. The track then records and monitors that channel
  only, after the bus's sections and fader, also with direct monitoring. With the whole bus a mono track monitors its
  downmix and records its first channel. An `input` without an `inputChannel` takes the whole bus, as do a track that
  stops being mono, a linked channel that can't take the channel and a bus preset whose bus at that place doesn't have
  it; removing the bus clears both. In the graph the bus's edge to the track maps that channel alone
  (`GraphDesc::channelMaps`). The input lists of the inspector, the mixer and the add track dialog offer a mono track
  each channel by name after its bus, "Stereo In - Left"; Shift in the mixer's list gives the selected tracks one after
  the other the single channels that follow, or the busses after a bus.
- **Group Track and Effect Track to Selected Tracks** (pp. 546, 554). `track.add` with `tracks` for a group track
  routes those tracks' outputs to the new group channel; for an effect track, each of them sends to the new effect
  channel with the send given by `send` (Add Effect Track to Send, p. 553), or else its first send without a
  destination, switched on, after the fader, at the user setting `audio.defaultSendLevel`. All in one undo step.
  Tracks that can't be routed are left out, as the reference routes those that can: tracks without an audio channel
  (MIDI, marker and ruler tracks, VCA tracks, folders without a group channel) and, without `send`, tracks whose sixteen
  sends all have a destination. A selected folder stands for its group channel, not for the tracks inside it, which
  are routed only when they are selected themselves. Tracks whose routing would close a loop are left out too, such
  as the group channel of the project's Group or FX folder that the new track goes into.
- **The project's Group, FX and VCA folders** (pp. 150-152, 154). `track.add` `projectFolder` puts a group, effect or
  VCA track into the first folder at the top level named Group, FX or VCA, which it adds at the end of the project if there is none, in
  the same undo step. The folder is found by its name, so after it is renamed the next such track gets a new one.
- **Default send level** (p. 552). The user setting `audio.defaultSendLevel` (0 dB) is the level of the sends that
  `track.add` makes, up to the project's maximum volume, and the level Ctrl-click gives a send's knob in the mixer.
- **Mute Pre-Send when Mute** (p. 1623). With the user setting `audio.mutePreSends` (off by default), muting a
  channel also mutes its pre-fader sends, with its mute button or its mute automation.
- **Feedback prevention.** Neither an output, a send nor an input may lead back to its channel through other outputs,
  sends and inputs, on or off (`routingLoops` in `document.h`), nor through the MIDI that a channel sends to another
  instrument, whose audio can go into a side-chain input: `channel.set` refuses them with "would make a loop", so the
  processing graph never has a cycle, however groups nest, effect channels send on to others and audio tracks record
  channels. Projects read from a file drop sends whose destination isn't a group or effect channel or would close a
  loop, and inputs that can't be one or would close a loop. An input child bus takes its audio from its parent, which
  counts in these loops too: a plugin on an input bus can't take a track that records the bus's child as its side-chain
  source.
- **Removing** a destination's track, or turning a folder's group channel off, clears the destination of the sends
  to it, which keep their other settings. Duplicating a folder sends the copies of the tracks inside to the copies of
  the group channels they sent to, as their outputs do.
- **Solo** treats a send like an output: a soloed channel keeps the channels it sends to heard, and a soloed effect
  channel the channels that send to it ([solo-mute-listen.md](solo-mute-listen.md)).
- **DAWproject** has sends: each send with a destination is a `Send` in its channel's `Sends`, with `destination`,
  `type` `pre` or `post`, a `Volume` as a linear gain and `Enable`. A project read from `project.xml` alone gets its
  first sixteen sends as sends 1 to 16, in order; GNUbase's extra entry keeps their numbers.

- **Automating destination switches** (p. 493). Every audio channel has the automation parameters `directRoute`,
  `number` 1 to 8, one per slot: 0 off, 1 on, stepped. `parameter.set` switches as `channel.set` `directRouting` does
  (a slot needs a destination; without Summing Mode, switching one on switches the others off) and goes on to
  `quickLink` channels and routing link groups. The switches always latch. Playback opens and closes each slot by its
  own lane, whatever Summing Mode says: lanes that have two slots on at once play both. A lane of a slot without a
  destination plays nothing. The lanes stay in GNUbase's entry of the project file. A top-level output bus has the same
  eight switches for its hardware slots: lanes of its own with the target `directRoute` (`automationLane.add` with
  `bus`), which the project window shows in the bus's row and `automationLane.targets` lists.
- **Recording destination switches.** While playback runs, `channel.set` and `parameter.set` write the switch into the
  lanes of every channel it goes on to, while the lane or the track writes. While lanes play, the stored state isn't
  what is heard, so the slots the command names are written whether or not they changed, and without Summing Mode every
  configured slot is written: one click records both halves of a switch. A lane without points first gets the state
  before the switch at the project's start (with initial values), so the switch plays back where it was made. `bus.set`
  `directRouting` writes an output bus's switches in the same way, while the lane or the bus writes. A click
  holds no control, so a locate or a cycle jump ends the pass and the next click writes again.

## In the audio graph

- graph::describe adds a node per configured send (NodeKind::Send). Both pre- and post-fader sends read raw
  channel-format audio from a shared PreFaderTap, ordered after the channel fader by an event connection, which also
  carries its path latency. Pre-fader sends tap after the strip sections, before volume and mute. Post-fader sends tap
  immediately after volume and mute, before the channel panner and post-fader inserts (reference manual p. 556). This
  changes older projects with post-fader inserts: those inserts no longer feed their sends. The dry path is unchanged.
  Each send applies its own panner and gain; linked panners read the channel pan and surround values from a separate
  buffer written by the fader every block, without re-sending automation or instrument events. Mono panning produces
  stereo; stereo offers balance or combined panning; a mono or stereo send into a wider destination has the surround
  panner, whose node puts out the destination's format, so the destination adds it directly. Sends whose formats differ
  without the surround panner are converted when the destination sums its inputs, in fixed node order. Independent pan
  and surround changes glide over 5 ms, retaining their ramps across graph rebuilds; cue send pan and surround changes
  glide the same way.
- **Gains.** `SendStrip` scales the audio by the send's gain from the render snapshot (0 while it is off), gliding from
  the gain of the last block over one block, so switching a send on or changing its level doesn't click; the channel's
  state keeps the gain across graph rebuilds. Each send number has two gains there, so that a send that gets another
  destination glides out of the old one while it glides into the new one from silence, as does a send that gets a
  destination again once its channel played: the old destination keeps a send node with a gain of 0
  (`graph::FadingSend`) until a rebuild finds it silent; if one of these nodes would close a loop, the rebuild drops
  them all, and every send leaving a destination stops at once. A pre-fader send doesn't follow the mute button, as with
  the reference's default (Mute Pre-Send when Mute off), unless `audio.mutePreSends` is on, but it is silent while its
  channel isn't heard because another is soloed or its track is disabled. With the setting, the fader's mute mutes the
  tap itself, frame by frame, from the mute button as from mute automation (the button plays as the mute lane's value
  where no automation reads), so the pre-fader sends glide out and in with the channel, from the automation's sample on,
  and a handover between the button and the automation lets nothing through. The setting changing rebuilds the graph;
  one built after it changed glides from how far the last one muted the tap (`ChannelState::preSendsMuted`) to its own
  over its first block (`MutedTap`), so the pre-fader sends of a muted channel glide out or in once; a channel's first
  tap, as when a send becomes pre-fader, starts at its own.
- **Wider sends.** A send in a wider format than its destination is converted while the destination sums its inputs,
  like an output ([channel-formats.md](channel-formats.md)): a stereo channel's send into a mono effect channel merges
  L and R at -3.01 dB each.
- **Direct routing.** The channel's audio for direct destinations leaves from the node after its post-fader slots
  (the channel node when it has none), after the fader and panner, in the panner's format, to each active direct
  destination, one connection per slot, converted as an output ([channel-formats.md](channel-formats.md)); an inactive
  slot adds no edge. The processing order puts destinations after the channel, and every configured destination, active
  or not, counts in loop prevention as outputs and sends do. Direct monitoring on the device is used only while the
  main output is the single active destination.
- **Switched direct routing.** While a channel has a reading `directRoute` lane with points, each of its configured
  destinations gets a node of its own (`NodeKind::DirectRoute`) between the channel and the destination, active or not,
  and `DirectRouteSwitch` scales it by the slot's curve, which the source strip writes into the send controls, so
  switching needs no graph rebuild and glides over 5 ms. The node of a route to a plugin's side-chain input connects to
  that input, as a route without lanes does. Such a channel is not monitored directly on the device. A
  channel without these lanes connects only its active destinations, as above. An output bus with a reading lane gets a
  node per configured hardware slot, slot 1 included, that its bus strip's switches scale in the same way. Listen,
  audition and the test signal follow the switches frame by frame, the main meters measure the first slot that is on at
  a block's end, and tracks that play into the bus aren't monitored directly. A mixdown takes the bus's audio before
  its hardware slots, so the switches don't change it.
- **Real time.** The tap is made and sized when the graph compiles; the audio thread only copies and scales samples.
- **Recording a channel or an output bus** (pp. 472–473). An audio track whose input is another channel or an output bus
  gets that one's node, after its fader and panner, as one more audio input of the track's first node, so the source's
  audio adds up there in node order as a send's does, and the processing order puts the source before the track. Its
  format converts into the track's as an output's does ([channel-formats.md](channel-formats.md)). The strip lets that
  audio through only while the track monitors or is record-enabled, gliding in and out as it does for an input bus, so a
  track that records nothing plays nothing of it. The recorder records it too: the engine hands it the source's node and
  channels every block, and each chunk holds them after the device's inputs, where only a track whose input is an input
  bus reads the device's ports ([recording.md](recording.md)). So an output bus as the input is no input bus:
  `RenderChannel::input` stays -1, which means an input bus and its device ports everywhere else, and the source is in
  `RenderChannel::inputMix` as a channel's is (`RenderTarget`). A track that records an output bus or a channel is
  monitored through the graph, also with direct monitoring on, since it has no device input to route.

## In the mixer

The Sends section's Panning button switches between levels and send panners. Link switches all sixteen panners together;
each send also has its own link button. Linked pan controls display the channel settings and stay disabled until
unlinked. Ctrl/Cmd-click centers an unlinked balance panner; combined left/right controls reset to -1 and 1, preserving
the full stereo spread. The controls use the engine API and cached channel events; pan gestures do not reread the
project. A send whose destination gives it the surround panner has a miniature of the room below them, which opens the
panner's window ([surround.md](surround.md)).

The mixer's strips have a Sends section (`.mixer-sends`, docking set `channel`, hidden by default and shown with Set
up Window Layout), with a row per send (sixteen, #1864; the section is at most 432 dp tall, as tall as eight sends
were, and gives way to the fader in a short window down to 100 dp, scrolling inside): its on switch, its destination
(a drop-down list of No Destination and the other group and effect channels, without those whose audio comes back to
the channel, which the engine would refuse as a loop: `ui::routesTo`), Pre for a pre-fader send and a knob for its
level, whose drag is one undo step (#716). They send `channel.set` and show the engine's values after every undo step,
as the strip's other sections do ([channel-strip.md](channel-strip.md)). Ctrl-click on a send's knob sets the default
send level, so it gives a send the level `track.add` gives it. The knob goes from silence to the project's maximum
volume on the faders' volume scale ([widgets.md](widgets.md)).
The destination list ends with Add Effect Track to Send (p. 554), which opens the add track dialog's effect page for
that send, as in the channel settings window ([channel-settings.md](channel-settings.md)). Output lists in the
inspector and the add track dialog offer effect channels too; the inspector's leaves out the channels that would close
a loop, as the destination lists do. The Routing section's Input list offers an audio track an input bus, an output
bus or a group or effect channel, and leaves out those whose audio would come back to the track (`ui::routesTo`), so
that the engine never refuses a choice the list makes; the inspector's Input Routing is the same list.

Right-clicking a send row or any of its controls opens its slot menu in the lower-zone mixer, docked or in a window of
its own, separate mixer windows and channel settings. Move to Pre-Fader or Move to Post-Fader names the position that
the action sets (p. 556), even when another client changes the send while the menu stays open. Add Effect Track to Send
(p. 554) opens the existing effect-track dialog for that track and send in the source window. It keeps the destination
until a track is added; undo restores the previous send. Other sends and tracks stay unchanged, subject to the existing
send-link settings.

`ui::Mixer` in `src/ui/mixer.cpp` creates the menu and handles its actions in C++, as the inspector does. It sends
`channel.set` for the named position and calls the existing effect-track dialog callback directly. Each send row and
control gets its context-menu attribute when the strip is built, without project reads when opening a menu. A menu
retains an observer of its source row; removing or rebuilding that row cancels its actions. Project resets clear the
remembered source even when channel ids are reused. The component removes its menu and listeners when destroyed, so
documents need no send-menu scripts or declarations. The menu uses the shared styling and adds no dialog styles.

The lower-zone mixer's floating panel uses the project window's channel section setup. Set up Window Layout can show
Sends, hide other sections, reorder them and save or recall a preset (pp. 439-440). Section changes reach every
container of that set in the project window and its floating panels; separate F3 mixer windows retain their own layout.
The floating panel keeps that setup when channels are added, its document reloads or it docks again. Its send menus use
the same engine commands and open Add Effect Track to Send in the floating window. Layout edits change user settings and
add no project undo steps. See [docking.md](docking.md).

The output, direct routing and send destination lists also offer the plugins with side-chaining on, as "Track / Plugin
Side-Chain", or "Track Side-Chain" for a hosted instrument (`ui::addSideChainChoices`): those with Side-Chaining
switched on, and those with a side-chain source or a route already, as in the reference, where side-chaining is
activated on the plugin first (p. 559). A loaded plugin with several side-chain inputs has an entry for each, "Track /
Plugin Side-Chain: Input". Those on channels whose audio would come back are left out. The modules of a channel strip
whose side-chain is on are there too, as "Track / Compressor Side-Chain" (#3370,
[channel-strip.md](channel-strip.md)).

Routing lists in the mixers, inspector, track controls, Add Track and Audio Connections place children immediately after
their parent and name them as Parent / Child (p. 813). Output, input and send choices follow child-parent edges when
excluding loops, including off sends and recording inputs. A child can remain a valid input when its downstream parent
is excluded. These helpers use the cached project; level-only edits add no project reads. The Audio Connections and Add
Bus layouts remain scoped to their dialog ids.

The track list's context menu has Group Track to Selected Tracks and Effect Track to Selected Tracks
(`track.addGroupToSelected`, `track.addEffectToSelected`): they open the add track dialog on the group or effect page,
and its Add Track passes the selected tracks as `tracks`. The group and effect pages have Add to Project 'Group' or
'FX' Folder (`projectFolder`).

The inspector's Sends section offers the sixteen audio sends on audio, instrument, group and effect channels and folders
with a group channel. Each slot has a qualified destination list, On, Pre and a level field. The lists exclude feedback
through outputs, off sends and recording inputs, using the cached project. Level gestures are one undo step and keep
their displayed value while the engine answers; level-only edits add no project reads. Ctrl/Cmd-click uses the current
default send level. The field covers -144 dB through the project's maximum volume. The slot's context menu moves it to
pre- or post-fader (p. 556) or opens Add Effect Track to Send for the selected tracks (pp. 553-554). The destination
list also offers that action. MIDI and VCA tracks have no audio Sends section.

The mixer strips have a Direct Routing section (`.mixer-direct-routing`, docking set `channel`, hidden by default and
shown with Set up Window Layout, also in the Channel Settings window), with eight rows: a slot button that activates the
slot and a destination list with the channel's output choices, without the channels whose audio comes back
(`ui::routesTo`) and without the destinations another slot of the same channel already uses, slot 1 mirroring the
channel's `output`. The section's context menu has Summing Mode, which lets several slots play together. Each control
sends `channel.set` `directRouting` and follows the engine's values after undo steps and other clients' changes, and
the slot buttons what the switches' automation lanes play at the cursor (#3018, [automation.md](automation.md)); slot
1's destination is also the Routing section's output. With several channels selected, a slot's destination list or
activation button changed with Shift+Alt held (also picking the destination the list already shows) and Summing Mode in
the section's menu go on to the other selected channels (`quickLink`, one undo step), and to a link group's channels
that link the routing, which is how Summing Mode is set for all channels at once (p. 494); Alt or Sus change one channel
alone. The mixer's Functions menu has Direct Routing: Summing Mode, a toggle that sets it for every selected audio
channel and output bus with direct routing in one undo step; it is enabled while one is selected and checked while all
of them sum. The Channel Settings window has the section for its channel too
([channel-settings.md](channel-settings.md)).

Output-bus strips show the same Direct Routing section and Summing Mode context menu. Their rows choose hardware formats
and individual device ports, using Show As names and retaining hidden or missing assignments. Slot 1 follows the bus's
ports in Audio Connections; editing an automatic mapping resolves its other ports first. No Destination clears an extra
mapping. Device changes refresh the choices. Bus level-only changes read no additional project state.

## Audio Connections

Studio > Audio Connections and F4 (`window.audioConnections`) show the Audio Connections dialog
(`resources/ui/audio-connections.rml`) in the settings window ([settings-window.md](settings-window.md));
`dialog.audioConnections` opens it as a modal dialog. Its Inputs and Outputs pages show the busses of that direction, their names, formats, audio
device and per-channel device ports (pp. 35–44, 52–53). Add Bus opens the Add Input Bus or Add Output Bus dialog: its
Configuration list comes from `bus.add`'s schema, and an empty Name uses the engine's default name. A bus name is
committed with Return; Remove removes that bus and its children; Main Mix chooses the default output bus. Each edit uses
the corresponding `bus.*` command and takes its usual undo step. There is one connections dialog and one Add Bus dialog,
including across windows; opening either again brings it to the front.

A port list shows visible device ports using their Show As names and up to three assignments in brackets, busses first
and then cue mixes, then the number of further assignments. Not Connected disconnects one channel. A current hidden or
missing port remains visible as Hidden or Missing, and editing another channel keeps that assignment. Editing a bus on
automatic ports first resolves its other channels to device names, so they keep their connections. Child busses show
their inherited ports with disabled controls. Each bus expands or collapses, and Expand All and Collapse All change
every bus. A collapsed bus keeps its first port visible (p. 36).

Presets lists the standard, hardware and user presets of the page's direction. Choosing one applies it in one undo step;
Apply Preset reapplies the selected preset after later edits. Save Preset saves the current configuration under the
typed name, and Remove Preset is enabled only for a user preset. Audio Settings opens Studio Setup. The dialog follows
bus, project, device and port events from any client, including undo and redo, and changes of the saved presets. Closing
it unregisters its event handlers.

The Group/Effect page (pp. 36–37, 44) lists group and effect tracks with their names, formats and Output Routing. Add
Group and Add Effect open the existing Add Track dialog on their respective pages. Return commits a name with
`track.set`; Remove uses `track.remove`. The output lists reuse the mixer's routing helpers, offering output busses,
group, effect and folder channels, and leaving out every destination that would close a loop, including through sends
that are off or an audio track recording an output bus. They also offer the plugins with side-chaining on, with an
entry for each side-chain input of a loaded plugin, and follow `plugin.changed`, `plugin.sideChainInputsChanged` and
the side-chain switch of a hosted instrument. Track and routing events update the page. A cached routing signature
ignores changes confined to levels, pan and processing, so channel faders, send levels and bus faders cause no
whole-project reads here.

Add Child Bus on a surround input/output bus or group/effect channel opens Add Bus with that parent (pp. 43, 811–813).
Configuration offers smaller formats; each child channel chooses a parent channel, starting with the parent's first
channels. `bus.add` receives the explicit `parentChannels` mapping. Input/output children show inherited device ports;
group/effect children appear below their parent with their mapped channel numbers and no hardware-port controls. Return
renames a child with `bus.set`; Remove removes it with `bus.remove`, with undo restoring its users. The parent's toggle
and Expand All/Collapse All show or hide group/effect children. Duplicate parent channels are refused without changing
the project. A project reset closes Add Bus.

The Control Room page (p. 40) lists the cue mixes with their names, formats and device ports, using the port lists of the
other pages; it is described in [control-room.md](control-room.md). The External Effects page (pp. 46-51) sets up the
hardware effects of this computer and the External Instruments page (pp. 48-51) its hardware instruments; both are
described in [external-hardware.md](external-hardware.md).

The input and output lists support Ctrl/Cmd-click to toggle a bus and Shift-click to select a range (p. 52). Editing a
selected name with Return uses `bus.rename` for several selected busses: numbers or capital letters increment from the
edited bus down the list, then wrap to the top. Remove Selected Busses, also in the context menu, and Backspace with the
list focused remove the selection through one `history.transaction`. A selected child whose parent is also selected is
removed with that parent. Backspace in a text field edits the text.

Changing the first port of the first selected bus with Shift assigns consecutive visible device ports across the
selected top-level busses, channel by channel. Shift+Alt/Opt starts each bus at the same chosen port, repeating the
mapping. Channels beyond the available ports become Not Connected; children keep their inherited mappings. The changes
are one transaction and one undo step. The connection and Add Bus styles are scoped to their dialog ids.

The dialog's text comes from the string table (`audioConnections.*`, `common.*`, `bus.*` and `format.*`), keeping bus,
track, device, port and preset names as user data with the fixed choices beside them audited in pseudo mode;
`tests/localizeddialogs_ui_tests.cpp` audits all six pages, a user preset, hidden and missing ports, child busses and
the context menu.

Audio sends expose sendLevel (dB), sendOn (0 off, 1 on) and sendPreFader (0 post, 1 pre), each with number 1-16, in
parameter.list and the automation parameter chooser's Sends group. On and pre/post lanes are stepped curves. On
transitions and pre/post crossfades run over 5 ms to avoid clicks, starting at the point's sample without rebuilding the
graph. Pre/post playback mixes the two unpanned taps with the ramp's complementary weights. Pre-fader taps stay before
the fader; post-fader taps stay immediately after volume and mute, before the channel panner and post-fader inserts
(reference manual p. 556). Each send still applies its own panner. A send with only level automation keeps its static On
switch and its one-block On/off fade. Solo/disable changes also fade over one block: the post tap already carries that
fade, and the send applies it to the pre tap. Reading disabled and virgin-territory gaps restore each control's static
value. Changing destinations preserves the old route's fade out and the new route's fade in.

parameter.set and the inspector's and mixer's channel.set edits of level, On and pre/post record write passes through
the existing Touch, Auto-Latch and Cross-Over modes (reference manual pp. 870-872). All three lane kinds round-trip in
the native project entry. Configured sends export and import Volume and Enable automation through standard DAWproject
XML; pre/post automation stays in the native entry because the standard send position is an attribute, without an
automatable parameter. XML packs configured sends into consecutive slots, and their curves follow those slots. Both
audio taps and the control buffer are prepared even before automation is enabled, so new curves can play on the old
graph immediately. A replacement tap chases only send controls, including while stopped and on flat curves; an unchanged
instrument keeps its program and MIDI controllers.

## Missing Ports

A project whose busses name ports that the audio device doesn't have is silent on them (pp. 41, 132,
[busses.md](busses.md)). When a project opens or is created, or another audio device opens, and `audio.ports` lists
missing ports, the Missing Ports dialog opens (`resources/ui/missing-ports.rml`, #2918, `AppUi::showMissingPorts`): a
row per missing port with its direction, its name and the busses and cue mixes that use it, and a list of the device's
visible ports of that direction. OK sends `bus.remapPorts` with the ports chosen, one undo step per direction; those
left at Keep as Missing keep their names, and Cancel keeps all of them. It opens once per project and device, not after
bus edits. It doesn't open while the device has no port to offer or a fallback stands in for a lost or failed device,
whose ports may come back; it opens once that device is back or the user keeps the fallback as the device. Over the
start screen it waits until that is left with the open project kept, also by cancelling what was chosen there. A start
screen that is about to open counts too: the one Close Project opens, and the one that Rename, Delete and Hub Settings
lead back to, unless their window closes with them. So does a project that opens in place of a discarded one whose new
files are deleted first, and one dropped on the start screen.

## Not yet

Bulk direct routing of output busses (their destinations are hardware ports). External
instruments (#1867; for external effects see `external-hardware.md`) and Control Room (#191) are outside the first
release and belong to milestone M19.

## Checks

- `tests/busautomation_tests.cpp` (switch automation of output busses): the targets, lanes switching between two pairs
  of ports and back after a locate, the set slots without reading, saving and loading, the refused busses and slots, a
  switch recorded with `bus.set` in both lanes and played back where it was made, its lanes copied and pasted onto its
  own and another output bus, and the test signal and the main meter following them.
- `tests/routing_tests.cpp` (switch automation): the `directRoute` targets, `parameter.set` switching as `channel.set`
  and refusing a slot without a destination, save and load, sample-accurate switching at block sizes 64 and 127 with the
  graph's switch nodes, and write passes from `channel.set` and `parameter.set` for a channel and its `quickLink`
  channel that keep the switch after the button is released.
- `tests/routing_tests.cpp`: send On/pre-post target discovery, stepped points, bounds, native persistence, Touch, Auto-
  Latch and Cross-Over recording via parameter and channel edits, and sample-accurate playback at block sizes 64 and
  127; one-block send-off fades and solo-out/restore fades on pre/post sends for all three send lane kinds.
  `tests/automation_tests.cpp` extends tap handover and instrument MIDI-preservation checks to both switches, including
  newly enabled curves on existing taps and retaining the last tap while a removed destination fades.
  `tests/dawproject_tests.cpp` checks send Enable automation through standard XML alone.
  `tests/automationtracks_tests.cpp` picks level, On and pre/post in the parameter selector at 1024x600 and 1024x684, in
  Debug and Release.

- `tests/graph_tests.cpp` installs real fader tap writers and send processors when checking send delay-line identity
  across a rebuild. It checks the audible send before the swap, both stereo channels, pre/post sends and blocks of 4,
  16 and 64 frames, including a block shorter than the compensation delay. The original two-path and three-path sums
  remain unchanged.

- `tests/routing_tests.cpp`: native persistence, clipboard settings, legacy load, new-track link defaults, linked-edit
  refusal and undo; independent mono and stereo balance/combined send panning with pre/post taps and post-fader inserts,
  linked pan bypass and independent sends under bypass; linked pan automation at block sizes 64 and 127.
  `tests/mixerwindow_tests.cpp` checks linked values and disabled controls, unlinking, a drag that moves only the send,
  no repeated project reads, all-send linking and undo, and Ctrl/Cmd-click centering and combined left/right resets at
  1024x600 and 1024x684 in Debug and Release.

- `tests/bus_tests.cpp`: output-bus direct routing mirrors slot 1, switches and sums hardware mappings, leaves summing,
  clears active slots, refuses invalid mappings and input/child busses atomically, saves and loads, undoes, preserves
  presets and last used configurations, reports and remaps missing ports in slot 8, and plays after the bus fader with
  downmixing. `tests/mixerwindow_tests.cpp` operates hardware port choices, activation, Summing Mode and undo at
  1024x600 and 1024x684 in Debug and Release, and follows slot 1 after another client's port edit.

- `tests/automation_tests.cpp`: send-level tap handover after the old strip consumed new automation, on instrument,
  group and effect channels, playing and stopped, with zero or stale ramps and with all insert slots occupied; replacing
  a tap on an unchanged instrument preserves its program and static MIDI volume/pan.

- `tests/automationtracks_tests.cpp`: the parameter selector includes all sixteen sends and selects Send 16 level at
  1024x600 and 1024x684 in Debug and Release.

- `tests/routing_tests.cpp` (#1864): all sixteen sends, each to its own effect channel at its own level, are heard
  at those levels pre- and post-fader and render bit-identically on 1, 2 and 4 threads; send 16 is automated and the
  numbers 0 and 17 are refused. `tests/dawproject_tests.cpp` round-trips sends 1, 9 and 16 through the entry and
  through `project.xml` alone, and loads an entry that has eight sends. `tests/mixerwindow_tests.cpp`: the send
  menus of send 16 in the mixer, the lower zone and channel settings.

- `tests/routing_tests.cpp`: send-level parameter discovery and validation, native save/load, pre/post-fader automation
  with and without inserts at two block sizes, independent sends, unread lanes, virgin territory, Off, locate chase,
  destination changes and write passes through parameter and channel commands. `tests/dawproject_tests.cpp` covers send
  Volume automation on XML-only load.

- `tests/mixerwindow_tests.cpp`: send-slot menus on the lower-zone mixer, separate mixer and channel settings at
  1024x600 and 1024x684, including send 16, explicit pre/post positions after another client's change, undo,
  effect creation in the source window, preserving other sends and channels, cancelling a removed source or a menu from
  the previous project with reused ids, listener cleanup on closing a window, and no malformed RML. These mouse-driven
  cases run in Debug and Release.
- `tests/mixerwindow_tests.cpp` also hosts a mixer without document scripts or menu declarations, operates the send menu
  and checks its removal with the component, at 1024x600 and 1024x684 in Debug and Release.
- `tests/mixerwindow_tests.cpp` covers the lower-zone mixer's floating panel in the send-menu cases, including the
  sixteenth send and the source-window effect dialog. Its section setup test covers Show All, Reset All, keyboard
  reorder, saving and recalling a preset, new channels, live reload, redocking and saved layout, with separate F3
  layout unchanged. The tests use 1024x600 and 1024x684 in Debug and Release.
- `tests/inspector_tests.cpp`: audio sends, child destination labels and feedback exclusion, On and pre/post edits with
  undo, the configured default send level, delayed level gestures with no project reads, selected-track effect creation
  and the section unavailable on MIDI tracks.
- `tests/missingports_ui_tests.cpp`: a project with a studio's port names opens Missing Ports, re-routing plays on the
  chosen output with an undo step per direction, Cancel keeps the names and only another project or device asks again,
  no dialog for ports the device has or busses without names, none under the start screen, while the device is lost or
  while a fallback plays, also one the UI hears of only after it asked, but once the start screen's choice is cancelled
  or fails or the fallback is kept, none before Close Project's start screen or behind its Rename and Hub Settings, but
  once these go with their window, and its text from the string table.
- One channel of an input bus: `tests/monitoring_tests.cpp` (heard through the graph and directly, undone, saved,
  refused where it doesn't apply, bus presets and removal, `track.add` and Q-Link), `tests/trackpresets_tests.cpp`
  (`track.import` onto a stereo and a mono bus), `tests/recording_tests.cpp` (the file, from the device's port and after
  the bus's sections) and the lists in `tests/inspector_tests.cpp`, `tests/mixerwindow_tests.cpp` and
  `tests/addtrack_tests.cpp`.
- `tests/audioconnections_ui_tests.cpp`: opening with F4 and the Studio menu without changing the busses; adding and
  renaming an output bus, Main Mix, removing a bus, undo and reopening; editing speaker ports, resolving automatic
  ports, keeping hidden and missing assignments, following renamed ports and showing child ports as inherited; saving,
  applying, undoing and removing presets, with input and output configurations kept separate; keeping the refresh helper
  out of the key-command list; expanding and collapsing busses while the first port stays visible, reporting command
  errors and following presets saved by another client. The Group/Effect page's Add Track dialogs, names, removal and
  loop-safe output lists, including off sends and recording from output busses, and each side-chain input of a loaded
  plugin, its switch and another client's change; no project reads for channel, send or bus levels; mapped child
  creation, invalid mappings, project reset and removing selected parents with their children;
  range and toggle selection, numbered and lettered bulk names, context-menu and Backspace removal, and consecutive or
  repeated port assignment, each with undo. `tests/localizeddialogs_ui_tests.cpp` audits the dialog in pseudo mode on
  its five pages, with assigned, hidden and missing ports, a user preset, child busses, the context menu and an engine
  error.
- `tests/audioconnections_ui_tests.cpp` also checks group/effect child creation and mapping, qualified choices, child
  rename, collapse, removal and undo, Add Track choices, and input/output feedback through group and hardware children.
  `tests/mixerwindow_tests.cpp` checks child sends and exclusion through a parent's off sends.
  `tests/trackpresets_tests.cpp`, `tests/renderinplace_tests.cpp` and `tests/mixerviews_tests.cpp` cover child
  destinations in file transfer, complete-path rendering and connected-channel lists.
- `tests/bus_tests.cpp`: switched and summed main-mix hardware routes carry Listen, audition and the test signal, with
  mono downmixing and wider speaker mappings, and the main meter follows the active output.
- `tests/bus_tests.cpp`: group/effect child mappings and invalid parents, graph entry before inserts, nested mapped
  playback and solo, cycle prevention through outputs and off sends, parent removal and subtree duplication with undo,
  project persistence and XML fallback, preserving children when hardware presets change, pasting child sends without
  feedback, pre/post-fader send gains and fades between mappings, and refusing incompatible parent format/channel-count
  changes while compatible changes survive undo, redo and project save/load.
- `tests/routing_tests.cpp`: `channel.set` sets, clamps, refuses and undoes sends; outputs and sends through nested
  groups and effect channels never close a loop; removing a destination and duplicating a folder; the send nodes of
  `graph.get`; rendered through the dummy device, post-fader sends follow the fader, pre-fader ones don't and play while
  the channel is muted, sends glide over a block when they come on, change level or get another destination (out of the
  old one, into the new one from silence), a send gliding out of a destination that now plays into its channel stops at
  once, and solo keeps the effect channels a soloed track sends to; outputs into effect channels; Mute Pre-Send when
  Mute with the mute button, with mute automation at two block sizes on a stereo channel, a channel with a plugin slot
  and a mono one with a panner, switched while the mute button or mute automation mutes the channel, a handover
  between the mute button and mute automation that lets nothing through, and a send that becomes pre-fader under mute
  automation; a stereo send into a mono effect channel; `track.add`'s `tracks` and `send` for group and effect tracks,
  the tracks it leaves out (also with `send`, and those whose routing would close a loop), its undo, and
  `projectFolder`; an audio track's input taking input and output busses and group, effect and folder channels, and
  refusing what isn't one of those and every input that would close a loop, through the group it plays into or that
  plays into it, through an effect channel in between and through an output bus, with the group's node feeding the
  track's in `graph.get` and processed before it; rendered through the dummy device, a track that monitors a group
  channel plays what the group plays, after the first block in which both strips glide their input in, and nothing
  while it doesn't monitor.
- `tests/routing_tests.cpp` also covers direct routing: the default slots, `channel.set` changing slots, switching and
  summing them, slot 1 mirroring the output, clearing the active destination and undo; refusing an empty active slot,
  invalid destinations, MIDI channels, loops including inactive routes, and a destination another slot of the same
  channel already uses, also in the same command; graph edges only for active slots; rendered through the dummy device,
  audio after the fader to one or several destinations and a direct route carrying the channel's post-fader slots'
  signal; folder duplication remapping routes, destination removal clearing them, project save/load, hand-edited loop
  cleanup and a hand-edited file whose repeated destination keeps the first slot, drops the later ones with a warning
  and saves cleanly.
- `tests/dawproject_tests.cpp` saves and loads sends, and reads them and outputs into effect channels from `project.xml`
  alone, including normalized independent and linked send Pan and pan bypass.
- `tests/mixerwindow_tests.cpp`: the Sends section picks a destination, switches a send on and before the fader,
  turns its level with the wheel, gives it the default send level with Ctrl-click, above +6 dB and silence too,
  and shows another client's change; the destination lists leave out the
  channels whose audio comes back, through sends and outputs, also after another client's change to another strip's
  channel; the Routing section's input list takes an output bus as the track's input, and follows the loops as the
  track's output changes.
- `tests/inspector_tests.cpp`: the output list leaves out the channels whose audio comes back; the input list offers
  the busses and group and effect channels, and neither those the track plays into nor those that play into it.
- `tests/mixerwindow_tests.cpp`: the Direct Routing section's slot 1 destination mirrors the output and is active,
  picking a destination and activating it switches slots, Summing Mode in the section's context menu lets several play,
  activating another slot switches back, the destination lists leave out destinations other slots use and offer them
  again when cleared, slot 1's destination changes the output, and another client's change shows.
- `tests/addtrack_tests.cpp`: Group and Effect Track to Selected Tracks through the dialog, Group Track to Selected
  Tracks with a Count of 2 and Keep Dialog Open, and Effect Track to Selected Tracks with a Count of 2.
- `tests/routing_tests.cpp` also checks `directRouting` going on to `quickLink` channels and to a link group's channels
  that link the routing: destination and activation, Summing Mode, a MIDI channel, a channel with the destination in
  another slot and a channel without a destination in the slot kept as they are, one undo step, and `linked` false and
  the group's routing off passing nothing. `tests/mixerwindow_tests.cpp`: Shift+Alt on a direct routing slot's list
  and activation button for two selected channels, a plain click changing one, and Summing Mode from the section's menu
  reaching a linked channel. `tests/mixerfunctions_ui_tests.cpp`: the Functions menu's Summing Mode, disabled without a
  selection, for one and two selected channels, in one undo step. `tests/channelsettings_tests.cpp`: the section in the
  Channel Settings window switching a slot.
- `tests/linkgroups_tests.cpp`: send panner settings going on to a linked channel, the pans by as much as they moved,
  stopping at 1, or as they are with `absolute`, the whole speaker states with `absolute`, a linked send panner keeping
  its settings until the command unlinks it, one undo step and `linked` false. `tests/routing_tests.cpp`: a send's
  surround panner on a 5.1 destination placing a mono send at C, Ls and L as its pan and front change, saved, loaded and
  refused out of range, and `sendPannerFor`'s choices for room destinations and Ambisonics.
