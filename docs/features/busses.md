# Input and output busses

The connections between the project and the audio hardware (#43, reference manual pp. 35–53). Busses belong to the
project: they are saved with it and their changes are undone like any other. The Inputs and Outputs pages of Audio
Connections use these commands ([routing.md](routing.md)).

- **Busses.** An input bus brings audio from device inputs to audio tracks, an output bus takes the mix to device outputs. Each has a name and a format: mono, stereo or a surround format ([channel-formats.md](channel-formats.md)); `speakers` in its JSON names the speaker of each channel, such as "L" and "R". `bus.add` adds one; without a name it is named after its format and direction ("Stereo In", "5.1 Out", then "Stereo In 2" and so on). `bus.set` renames one, changes its ports, its volume (the fader in the mixer, p. 440, in dB, clamped from -144 to the project's maximum volume) or makes it the main mix; `bus.remove` removes one together with its child busses, and disconnects the channels that used them.
- **Ports.** Each channel of a bus uses a device port, given by name: the device's own channel names, as `audio.ports` lists them ("Input 1", "Analog Out 3" and so on; a channel without a name is "Input n" or "Output n", and repeated names get " #2", " #3"). `ports` in `bus.add` and `bus.set` has one name per channel, or an empty name for a channel that uses no port. A bus that never got ports takes consecutive device ports in bus order: as many as the busses of its direction before it have channels are skipped. A new project's busses work that way on any device, and so do projects saved before ports existed. `bus.set` with `ports: []` goes back to that.
- **Non-exclusive ports.** A port can serve several busses. An input port feeds every input bus that uses it; output busses that share a port add up there, in bus order, so the result is the same every time. Ports that no output bus uses stay silent.
- **Names make projects portable.** Ports are stored by name, not by number, so a project finds its ports on another device whose ports have the same names, in any order (p. 41). Names that the device doesn't have are **missing ports**: their bus channels stay silent, and the project keeps the names, so it plays as before once it is back on its own device. `audio.ports` lists the device's ports with the busses that use each one (the device port menu, which shows them in brackets), each bus's ports on this device, and the missing ports with their busses; cue mixes are listed the same way ([control-room.md](control-room.md)). `bus.remapPorts` re-routes missing ports to ports of this device, which the Missing Ports dialog asks for when a project opens or the device changes (p. 132, [routing.md](routing.md#missing-ports)): it replaces port names in every bus of a direction, and for outputs in every cue mix, at once, one undo step. A bus on consecutive ports has no names to miss; where its ports run past the device's, e.g. an old project on a smaller device, `audio.ports` lists it under `beyondDevice` with the channels that stay silent, and `bus.set` gives it ports. Giving ports names of their own (the reference's "Show As") and hiding them come with the studio setup (#79).
- **Main mix.** One output bus is the main mix, the default output: new audio, group and effect channels are routed to it (p. 43). The first output bus becomes the main mix; `bus.set` with `mainMix: true` makes another one it. When the main mix is removed, the next output bus takes over. Busses report `mainMix`. Without the control room ([control-room.md](control-room.md)), the main mix is also the **monitoring bus** (p. 45).
- **Child busses** route tracks to some channels of a surround bus, or record some of its channels (p. 43): a stereo
  track to the Ls and Rs of a 5.1 output bus, say. A child bus has a `parent`, a top-level bus of the same direction or
  a group/effect channel (including a folder's group channel), a format, and `parentChannels`: the parent's channel each
  of its channels is, by index in the parent's speaker order. A channel parent is given by its channel id, not its track
  id, and implies output direction. Without a mapping, a child takes the speakers its format shares with its parent; its
  default name includes those speakers, such as "Stereo (Ls Rs)". Children have fewer channels than their parent, no
  duplicate mapping indices and no ports or main-mix assignment of their own. In the graph, an output child adds its
  mapped channels to its parent, an input child takes its channels from its parent's, and a group/effect child enters
  before its parent's inserts, strip and fader. Group/effect children accept outputs and pre/post-fader sends,
  participate in cycle checks and solo, and report null device ports. Removing the parent removes its children and
  disconnects their users; duplicating its track copies the children and remaps routes inside the copied subtree.
  Hardware presets leave these track-owned children alone. A parent channel's `channel.set` format or channel-count
  change is refused if any child would become as wide as its parent or have a mapped index outside the new format.
  Compatible changes keep every child and mapping; remove incompatible children before changing the parent format.
- **Renaming several busses** (p. 52): `bus.rename` gives a list of busses one name with an incrementing number or letter. The name ends in a number ("Out 1": "Out 2", "Out 3"; "Out 01": "Out 02") or in a space and a capital letter ("Bus A": "Bus B" up to "Bus Z"). The first bus listed gets the name as given; the others follow in bus order from there, and continue from the top.
- **Presets** (pp. 43–44): bus configurations of one direction, with their names, formats, ports, child busses, volumes
  and Pre/EQ/Strip sections. `bus.presets` lists three kinds: `standard` presets with one bus of a common format (mono,
  stereo, 5.1, 7.1), on the device's first ports; `hardware` presets made from the device's ports (as many mono busses
  as it has ports, and stereo busses on pairs of them); and the user's own, which `bus.savePreset` saves from the
  project and `bus.removePreset` removes. They are kept in the user setting `audio.busPresets`, for every project;
  saving and removing one changes the presets the settings file has then (`Engine::modifySetting`), so several GNUbase
  processes on one settings folder keep each other's presets (#452). `bus.applyPreset` replaces the project's busses of
  that direction with a preset's, one undo step: channels that used the old busses move to the new bus at the same place
  in the list, or to none (inputs) or the main mix (outputs) if there is none. A user preset named "Default" is applied
  to every new project (`project.new`), and to the project the engine starts with (#2119, as for the default color set
  in [colors](colors.md)); one that doesn't work, e.g. edited by hand, leaves the standard busses and a warning in the
  log. Without one, a new project gets the **last used configuration** (p. 44, #2218): the busses of the project that
  `project.new` replaces, with their names, formats, ports, child busses, volumes, Pre/EQ/Strip sections and which
  output bus is the main mix, which `project.new` keeps in the user setting `audio.lastBusConfiguration` (a New from a
  template keeps them too, though the template's own busses are what it opens), so that they also hold after a restart
  and for the project the engine starts with; a configuration that doesn't work, e.g. edited by hand with a format this
  build doesn't know, leaves the standard busses and a warning in the log, and an output bus whose `mainMix` isn't true
  counts as not being the main mix. A user preset hides a standard or hardware preset of the same name. Section settings
  are kept for both parent and child busses. Default section settings may be omitted; older presets and last used
  configurations load with unity pre gain and every section off. Saved section values use the same ranges and choices as
  `bus.set`.
- **The fader.** Every top-level bus has a volume, shown as its fader in the mixer (p. 440): an output bus's scales
  what goes to its device ports, an input bus's what the tracks record from it, and both scale what a mixdown render
  takes from the bus. The audio engine applies it on the bus's node in the graph, gliding to a new value over 5 ms while
  playing, except in the first block a bus ever plays, which has the value from its first frame, as every mixdown render
  starts with one (#2950), and measures the bus's meter after it, or after the bus's pre section where `meter.position`
  is `input` ([metering.md](metering.md)). Its volume has an automation lane owned by the bus, which plays after the
  sections and before the slot fader as a channel's does, and `bus.set` writes it while playback runs (#3214). It is
  saved with the project and kept in presets and the last used configuration. A step that changes only the volume
  announces a `bus.volume.changed`, which the UI's views that show no bus name or ports take as a step that needs no
  project read, as a channel's levels (#1881, [ui-engine-binding.md](ui-engine-binding.md)).
- **Processing sections.** Input and output busses have Pre, EQ and Strip settings through `bus.set`, with the same
  fields and ranges as `channel.set` ([channel-strip.md](channel-strip.md), #636, reference manual pp. 473–488). They
  run before the bus fader and meter, except that with `meter.position` `input` the meter sits after Pre and before
  EQ and Strip ([metering.md](metering.md)), and are saved with the project. Tracks record the input bus's processed
  graph output, so its settings are printed into the file. The graph allocates one recording feed per distinct source node,
  shared by tracks recording the same bus or channel. When the graph capture pool is full, input busses that do not fit
  record their mapped device ports without bus processing, with a warning in the log ([recording.md](recording.md));
  they still produce takes. The sections' parameters have automation lanes owned by the bus (#2339): they play before
  the fader, `bus.set` writes them and the mixer's R and W switch them ([channel-strip.md](channel-strip.md)).
- **Insert effects.** Top-level input and output busses have 16 insert slots (#2911, #3045, p. 545), before and after
  the fader ([plugin-slots.md](plugin-slots.md)). An output bus's are master effects; an input bus's process what tracks
  record from it, with the slots' latency compensated in the recording ([recording.md](recording.md)), without shifting
  the clips of the tracks the bus feeds, which play in time. The parameters of the plugins in a bus's slots have
  automation lanes owned by the bus, as the strip's do (#3045): they play behind the latency of the slots before, write
  with `parameter.set` and from the plugin's own editor, and go when the plugin is removed or moves to another channel
  or bus ([automation.md](automation.md)).
- **Events.** `bus.added`, `bus.changed`, `bus.volume.changed`, `bus.sections.changed` and `bus.removed`, as for every
  document change: a step that changes only volume announces `bus.volume.changed`; sections, with or without volume,
  announce `bus.sections.changed`; changes to names, ports, routing or insert slots announce `bus.changed`. Section and volume events
  carry the complete bus and update the mixer without full project reads. A new main mix changes two busses. The
  device's ports change with `audio.setDevice`, which emits `audio.changed`: clients ask `audio.ports` again then, and
  after `project.load`, to find missing ports.
- **DAWproject** has output busses as `master` channels and no input busses. The main mix is written as the first master
  channel, which other applications take as their main output. An output or send to a child is written as a route to its
  parent: the master's id for an output-bus child, or the channel's id for a group/effect child. Ports, input busses,
  child busses, their exact mappings and which bus is the main mix are in GNUbase's extra entry. A project read from
  `project.xml` alone gets the first master channel as its main mix and automatic ports.
- **Real time.** The audio engine works out each bus's device channels when it compiles the graph, from the device's
  port names, and hands them to the audio thread with the graph. The audio thread copies and adds samples, and runs the
  bus's processing sections with preallocated DSP state and parameter-event buffers.

Output busses also have eight direct hardware routing slots (`bus.set` `directRouting`, reference manual pp. 492–494;
[routing.md](routing.md)). Slot 1 is the existing port mapping; the others map hardware outputs in their own formats.
Only active slots reach the device, after the bus fader, with format conversion. Bus presets and the last used
configuration keep every slot and the summing state. Missing-port reporting and remapping cover inactive slots too.
Destination-switch automation remains a gap for both channels and busses.

## Checks

`tests/bus_tests.cpp` checks that user and Default presets, undo/redo, the last used configuration and a restarted
engine preserve parent and child Pre/EQ/Strip settings in both directions. It also checks atomic rejection of invalid
sections and bypass defaults in configurations without section objects.
