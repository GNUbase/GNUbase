# Plugin slots

Each channel with audio and each top-level bus has up to 16 plugin slots (#282, #2911, #3045). The `plugin.*` commands
change them in the document; the audio engine makes and runs their plugins from the render snapshot.

## Plugins in the engine

`engine::plugins::SlotInstances` makes, activates, deactivates and destroys the slots' plugins as jobs on the plugin
job thread (`HostManager::run`), never on the command or audio thread. Until a plugin is active for the device's
sample rate and block size, its slot node has no processor and passes the audio on.

`plugin.insert` takes a built-in effect (`builtin:<id>`) or an effect of another format the plugin scan knows
(`<format>:<id>`, see `plugins.get`), such as a scanned CLAP or VST3 effect. As for a plugin instrument (#73), the
plugin must be an effect the selectors offer: not hidden and in its kind's active collection; in the safe mode no
third-party plugin is inserted. A built-in effect runs inside the engine; an effect of another format runs in a plugin
host process through the remote factory, made and activated like an instrument slot's plugin, and the slot takes the
descriptor's name. `external:<name>` is an external effect, hardware behind the device's ports (`external-hardware.md`).

A plugin that a graph may still process leaves the graph first: the command thread builds and publishes a graph
without it, and only once the audio thread runs that graph (or no device runs) is the plugin deactivated, activated
again or destroyed. `SlotInstances` waits for that on a thread of its own, so the job thread goes on making other
plugins meanwhile. That thread sleeps on a semaphore (`rt::Semaphore`) and checks again only when it is woken
(`SlotInstances::wake`): by the audio thread when it starts a newer graph (a semaphore release, which never blocks),
when the device stops, when another plugin is to leave, and when the slots close. Nothing polls.

Every note-on a plugin gets is followed by a note-off (#3168). `PluginSlot` keeps which notes sound in its plugin. A
note-off the plugin can't get goes out at the start of its next block: one that comes while the plugin is inactive or
the main thread uses it, or in a block the host process never got, as it was still busy with the blocks before, e.g.
with a plugin that loads its sounds with its first note. When a plugin was activated again, e.g. as its latency changed,
the notes that sounded before end in its first block. The reset after a lost block isn't enough, as some plugins keep
their voices over it.

A preset or state loads into a plugin that stays in the graph. What the audio thread reads of the parameters (ids, set
values that wait, open gestures) is therefore a `PluginSlot::ParameterTable`, whose parameter list never changes. Another
list is another table: the main thread publishes it, and the audio thread takes it over at the start of a block, moves
the open gestures by parameter id, ends those whose parameter the new list lacks (all of them if the plugin is inactive)
and stores the serial number of the table it holds. The main thread frees only older tables, so the audio thread takes
no lock and never sees a freed one. A hosted plugin's proxy takes over another parameter list only while the plugin is
inactive, so during playback only plugins in the engine's process change it.

## Pre- and post-fader slots (#113)

An audio channel's `preFaderSlots` (in `project.get`, 0 to 16, 16 by default: every slot before the fader) is the number
of its slots, from the top, that pass the audio before the fader (reference manual pp. 477, 544); the slots below it
pass it after the fader. `channel.set` `preFaderSlots` changes it in one undo step and emits `channel.changed`. A slot's
`index` decides its side, so a slot inserted or moved across the divider changes side with its position; `plugin.get`,
`plugin.list` and the other `plugin.*` results report each slot's `preFader`. Post-fader slots run after the channel's
strip sections, fader, panner and mute, in the channel's output format (stereo for a mono channel's panner onto a stereo
destination), before its output and direct routes, post-fader sends and side-chain sources, its listen bus, its VCA
meter and the tracks that record from it; pre-fader sends and side-chain sources still tap the channel before the fader.
The processing graph puts a channel's source node and pre-fader slot nodes before its channel node, and its post-fader
slot nodes after it (`graph.get`); a split output (#638) on a post-fader slot routes its sides to their destinations and
leaves its own channel's output silent. Mixer snapshots, channel settings copies and mixer channel files keep
`preFaderSlots` with the inserts.

## Busses: master effects and input effects (#2911, #3045)

A top-level input or output bus has `slots` and `preFaderSlots` as a channel has them (reference manual pp. 544-545);
child busses have none. `Slot::channel` is the bus's id then, and `insertChain` finds the slots of either. The commands
take the bus's id as `channel`: `plugin.insert`, `plugin.move` and `plugin.copy` (also between a channel and a bus),
`plugin.list`, the FX chain presets, and `parameter.list`, `parameter.get` and `parameter.set`, which have only the
plugins' parameters of a bus. `bus.set` `preFaderSlots` moves the divider. A change of a bus's slots announces
`bus.changed` where a channel's announces `channel.changed`.

The order is a channel's: the pre section, the slots before the fader, the equalizer and dynamics, the fader, the slots
after it. In the graph a bus with slots gets a `busSource` node, which everything that plays into the bus reaches, the
metronome's click too, then its slot nodes, with a `busFader` node before the first post-fader one. The bus's own node
comes last and is what the device, recordings of the bus and exports take; without post-fader slots it runs the fader
itself. For an input bus with slots the device's input is written into its `busSource` node before the pre section and
slots, so what tracks record from it goes through them and their latency is compensated in the recording like the bus's
own sections ([recording.md](recording.md)). The plugins' latency counts in the bus's path: on an output bus it delays
every output that plays on the device as much; on an input bus it delays the live input the bus brings, which the
recording compensates for, not the clips of the tracks it feeds, which play in time. The bus's meter shows its output,
after the post-fader slots, with `meter.position` `postPanner`.

The slots go with their bus (`bus.remove`, `bus.applyPreset`; presets keep no inserts) and come back with undo. Reset
Mixer Channels empties them, and mixer snapshots keep and recall them. A complete signal path rendered in place has them
only with + Master FX. In `project.xml` output busses' slots are devices of the master channel; input busses and their
slots stay in GNUbase's entry.

A plugin on a bus can take side-chain sources (`plugin.set` `sideChain`), but nothing is routed to its side-chain input
as an output or send, and its output can't be split. A track that records a child bus of the plugin's bus can't be a
side-chain source, since the parent, the child and the track would close a loop; `plugin.set` and `channel.set` refuse
it in either order. Its parameters have automation lanes owned by the bus (#3045): `automationLane.add` and
`automationLane.targets` take them as `plugin` targets, `parameter.set` and the plugin's own editor write them while the
lane or the bus writes, and they play behind the latency of the slots before ([automation.md](automation.md),
[channel-strip.md](channel-strip.md)). The lanes go when the plugin is removed or moves to another channel or bus, and
undo brings them back.

## Moving and copying (#2914)

`plugin.move` takes a slot to an index of its own or another channel; the slots from there on move down (reference manual
pp. 546-547). A move to another channel drops the plugin's automation and side-chain connections, and a split output
that would close a loop from there or be on a bus.

`plugin.copy` puts a copy there. A hosted plugin is asked for its state, as `track.duplicate` does, since its own editor
may have changed it. The copy keeps bypass, active and the A/B settings, and has no split, side-chain connections or
automation.

## Instrument slots (#73)

An instrument track's or a standalone rack return's `instrument` may name a plugin id (`<format>:<id>`) instead of a
built-in instrument. The render snapshot then carries the instrument as a slot of its own
(`RenderChannel::instrumentSlot`), with the channel's id, and `engine::plugins::SlotInstances` makes it like any other
slot: a built-in plugin id through the slot factory, another format through a plugin host process
(`HostManager::loadHere`, on the plugin job thread). A plugin instrument needs no device input: the channel's
`InstrumentChannel` plays the track's parts and the MIDI tracks routed to it into the plugin, sample-accurately, and
takes the plugin's main output as the channel's source, before its insert slots. The plugin's reported latency reaches
the graph through the instrument channel, so delay compensation covers it like a built-in instrument's (which reports
none) and like an effect slot's (#71). Until the plugin is active, the track plays silence, and when the plugin's
processor changes, e.g. after a restart, the instrument channel is made again. The instrument slot's status is not a
`plugin.changed` event yet: only a channel's insert slots are announced; `plugin.problems` lists an instrument that
couldn't be loaded ([Plugins that couldn't be loaded](#plugins-that-couldnt-be-loaded)).

`channel.set`, `track.add` and `instrument.createRack` accept a plugin instrument id only if the plugin manager knows
it, it is an instrument and the selectors offer it (not hidden and in its kind's active collection), as `plugin.insert`
does; in the safe mode no third-party instrument loads at all. An id a project file names but this build can't make
stays a failed slot, which is retried once a plugin scan finds the plugin, or when the instrument changes.

If the channel's track is frozen, the freeze file replaces the instrument too, as for a built-in instrument.

The parameters a hosted instrument reported when the engine made it are in `plugin.parameters`, whose slot is the
channel's id, and `parameter.list` lists them as `instrument` targets with the plugin's own texts and module groups.
`parameter.set` sets their static values in the channel's `instrumentParameters`, in one undo step, and undo and redo
restore them; the render snapshot carries them in the instrument slot's `parameters`, with its reported
`parameterInfos`, and sends them to the plugin on top of its state. The channel's `instrumentState` is the plugin's own
state blob from a file: the render snapshot passes it as the slot's state, so `SlotInstances` loads it into a new plugin
before the set values and makes a new instance when it changes. GNUbase's entry saves the blob as base64 and, for the
formats DAWproject names, the channel's instrument is a device with `deviceRole="instrument"` in its `Devices`, its
`State` the file under `plugins/` named after the channel's id (its slot id); a file without GNUbase's entry reads an
instrument track's instrument id and state back from there, and other applications can still open the file, while an
instrument-role device on a track that doesn't play instruments is ignored. Automation lanes may target the instrument's
reported parameters as `instrument` targets, and they play into the plugin. Loading another instrument clears its state
and values. The plugin preset commands (`plugin.presets`, `plugin.loadPreset`, `plugin.stepPreset`, `plugin.savePreset`,
`plugin.removePreset`, `plugin.copySettings` and `plugin.pasteSettings`) take the channel's id as the slot for a hosted
instrument; loading a preset replaces the channel's `instrumentState` and `instrumentParameters` in one undo step named
Load plugin preset, emits `channel.changed`, and the job's result has the `channel`.

## Outputs of a hosted instrument (#73)

A plugin instrument may have audio outputs beside its main one, which plays on the instrument's own channel: the first
output the plugin flags as a main one, or its first output without such a flag. All others are further ones, also when
the plugin flags them as main too, as many VST3 instruments do.
`instrument.outputs` lists them all with their names and channel counts once the plugin is loaded, and
`instrument.setOutputActive` (`channel`, `output`, `active`) activates or deactivates a further one (Activate Outputs,
reference manual pp. 987-988). An active output plays on a return channel of its own (p. 74): a rack return
(`rackInstrument` track) right after the instrument's track, named after the track and the output, in the output's
format and routed as the instrument's channel. Its channel has `instrumentOutput` with the instrument's `channel` and
the `output`; it has inserts, sends, fader, routing and automation like any other, but loads no instrument and takes no
MIDI. Deactivating the output removes the track. Each is one undo step.

The returns keep their outputs when another instrument is loaded; one whose output that instrument doesn't have, or
plays as its main one, is silent. Removing the instrument's track leaves its returns unloaded. A return duplicated
without its instrument or one from a track preset is unloaded too. Duplicating a folder with both connects the copied
returns to the copied instrument. A return whose audio comes back to the instrument, e.g. through a side-chain, is
refused as a loop. Freeze captures all active outputs together, with a freeze file for the main channel and each return
([render-in-place.md](render-in-place.md)). An instrument's output activation cannot change during a freeze or while its
files are playing. A soloed return is heard without the instrument's own channel, including while frozen
([solo-mute-listen.md](solo-mute-listen.md)). The returns are saved in GNUbase's entry of the project file. On loading,
one without its instrument or that would close a loop is unloaded.

In the render snapshot a return has the instrument's channel index and port (`RenderChannel::outputOf`), and the
instrument's slot the set of active ports (`RenderSlot::outputs`). `PluginSlot` switches the ports with
`AudioPortsActivation` while it activates the plugin, so a change takes the plugin out of the graph and activates it
again, as a restart request does; the instrument is silent for that moment. `PluginSlotOutput`, the source of the
return's channel, copies the port's buffer of the block the slot just processed. Its node follows the instrument's by an
event connection, as a pre-fader send's follows its channel, so it is processed after it and has the instrument's
latency in its path. An instrument with active outputs always has a source node of its own, so that the latency of its
channel's strip doesn't count for the returns.

## Stereo outputs as two mono ones (#638)

Some plugins offer a stereo output only. `plugin.set` `split` treats such a pair as two mono outputs: `split` gives
`left` and `right`, the mono channels the slot's left and right side are routed to, and `split: null` turns it off
(off by default). While it is set, `left` or `right` alone changes that side and keeps the other, so that a list that
still shows an older choice can't undo it. The slot's own channel gets no audio from a split output; each side reaches
its destination through a channel-mapped connection into that channel's first graph node, before its inserts, so the
destination track has its own effects, routing and pan for that side. Both sides may go to the same channel, which then
carries their sum. Any plugin in a slot works this way, instruments and effects alike.

The destinations must be mono channels with audio, and routing to them must not close a loop: `routingLoops` follows
the split edges like a send's, so `plugin.set` refuses a split that would make a loop, and so does the routing that
would complete one through an existing split. A destination that is removed turns the split off (`disconnect`), a
format change away from mono on a destination is refused, and a copy of the slot (track duplication, pasted channel
settings) keeps it off. A split slot's node runs in at least stereo even on a mono channel, so both sides of the
plugin's output survive, and its plugin is made for that many channels; the mono channel feeds it through the usual
mono to stereo conversion. In the render snapshot the destinations are channel indices (`RenderSlot::splitLeft` and
`splitRight`), and solo treats them as played into, like a send's destination. The split is saved with the project,
in the native entry and so in DAWproject's own entry, and a file's split to a missing or non-mono channel, or one
that would close a loop, is dropped on load.

## Side-chain sources (#74)

Many effects and instruments have side-chain inputs beside their main input: `AudioPorts` gives the other inputs
(reference manual pp. 558-561, 996-997). `plugin.set` `sideChain` gives the sources of a slot's side-chain inputs as a
list of `{input, channel, level, preFader, enabled}`. Each source sends audio from `channel` into the plugin's side-chain
input `input` (0 for the first), at `level` in dB, after the source channel's fader, or before it with `preFader`.
`enabled` defaults to true. Sources into one input add up in their list order. `sideChain: null` or an empty array
removes the sources. `instrument.setSideChain` gives the same list for the hosted instrument of an instrument track or
rack return, saved as the channel's `instrumentSideChain`. The engine refuses a source channel whose audio would come
back to the slot's or instrument's channel, a MIDI source channel, or a level outside the fader's range. `routingLoops`
follows side-chain edges as it follows sends, and the MIDI that a channel sends to other instruments, which leaves it
before its inserts. The project saves the sources in GNUbase's entry. Loading a project drops sources from missing or
MIDI channels, sources at levels out of range, and sources that would close a loop, as it does for send destinations.
Removing a channel also removes it from the source lists.

Both commands accept `sideChainEnabled` to switch the plugin's side-chain inputs independently of its sources and
incoming routes. Switching off silences all incoming side-chain audio and preserves every connection. Loop prevention
continues to follow configured connections while the plugin or a source is off. The switch is undoable and saved in
GNUbase's project data (`instrumentSideChainEnabled` on an instrument channel). Moving an effect within its channel
keeps its switch and sources. Copying an effect or moving it to another channel clears both (p. 558). Loading another
instrument or copying its track without its connections clears the instrument's switch and sources too. With no saved
switch, the engine enables the ports whenever the plugin has a configured connection, even if the plugin defaults its
side-chain ports to off. `plugin.sideChainRouting` gives the names and count of the loaded plugin's auxiliary inputs,
the switch state, and every configured connection as a separate row, including disabled connections.

Plugins with `AudioPortsActivation` switch their auxiliary input ports as well. Plugins that support switching while
processing do so between blocks. Other plugins restart through the same retirement and activation path used to switch
instrument outputs, so their main signal can briefly pass through an insert unchanged or be silent on an instrument.

Built-in effects that a signal can drive have side-chain inputs too: the compressor, the gate and the delay each have
one, which `BuiltinPlugin` adds as an input port after the main one (`BuiltinInfo::sideChainInputs`, `processor.list`'s
`sideChainInputs`). The slot feeds it like any plugin's side-chain input and switches the port with
`AudioPortsActivation` between blocks. While the port is on, the side-chain signal drives the detection of the
compressor and the gate, so the main signal gets the gain that gives, and ducks the delay's echoes while it is above the
delay's Threshold, which return once it drops below it (reference manual p. 559); off, which is the default, the
detector follows the main input and the echoes play. Set up Side-Chain Routing, the switch and the routes work for them
as for any plugin, and so does routing a channel's output or a send to the port. Built-in instruments have no side-chain
input, and hosted instruments bring their own ([instrument-rack.md](instrument-rack.md)).

In the render snapshot a source is its channel's index and level (`RenderSlot::sideChain`, for a channel's slots and
its `instrumentSlot`). `graph::describe` adds a `Send` node per source, after the source channel's other sends,
whichever channel the slot or instrument is on: a post-fader source receives the source channel's output in its output
format, a pre-fader one the source channel's pre-fader tap and follows it by an event connection, as a send does.
`SideChainStrip` glides the source's gain over a block, as a send's does; the destination channel keeps the gain, by
the slot's index there and the source's, or by the instrument slot's index for the channel's instrument. The send node
reaches the slot's node, or the node that runs the instrument (its channel source node when it has slots, else its
channel node), by a connection whose `port` is the side-chain input index; the graph orders the source before the
destination and counts the edge in its cycle check, and `graph.get` lists those sources apart from the node's audio
inputs, each with its input's index. `CompiledGraph` sums each side-chain input's sources in node order into a bus of
the node's format; `InstrumentChannel` passes the node's side-chain buses to its instrument, and `PluginSlot` copies
each bus into the plugin's input ports after the main one, or into every input port when the plugin has no main input
(an instrument with only side-chain inputs), so a remote plugin gets them through its audio connection too. A
side-chain input counts in the node's path latency like any other input: the longest path into the node sets its
latency, and every input whose path is shorter, main or side-chain, gets a delay line of the difference, so the main
and side-chain signals line up and the output stays bit-identical for any number of processing threads.

### Routes to a side-chain input (#74)

A source copies a channel's audio into the side-chain. To play a channel only through the plugin, or a share of it, its
routing goes there instead (reference manual pp. 559, 996-997): `channel.set` `output`, a `directRouting` slot or a
send's `destination` takes the plugin's slot id, or the channel id of a hosted plugin instrument, whose slot has that
id (`isSideChainDestination`; a built-in instrument has no side-chain input). The audio adds to the sources of the
plugin's first side-chain input, or of the one that `outputSideChainInput` (for `output`) or `sideChainInput` (beside a
send's or slot's `destination`) gives, 0 for the first, which `project.get` leaves out. A new destination without it
goes to the first input, linked channels take it with the destination, and it goes with the destination when that is
cleared. If a channel sends to an input as a side-chain source and also routes its output to that input, both
connections play. With both at 0 dB and carrying the same signal, the sum is twice the signal's amplitude. Audio for an
input the plugin lacks goes nowhere. A route counts in the loop check as one to the plugin's channel, on or off, solo
keeps the two heard together, and a direct routing slot can't repeat it: two routes to different side-chain inputs of
the same plugin are different destinations, while two routes to the same input repeat. A send that moves to another
input of its plugin glides out of the one while it glides into the other.

As the side-chain sources do (p. 558), routes stay while the plugin moves within its channel and are cleared, in the
same undo step, when it is removed or replaced or moves to another channel, when another instrument loads and when its
track goes (`disconnectSideChain`, `dropDestinations`). A hand-edited route to a plugin that isn't there or that would
close a loop is dropped on load. Tracks imported from another project and those in a duplicated folder keep their routes
to plugins that came along, as routes to the copies. `mixer.loadChannels` keeps a send to a plugin that is still in its
slot. The routes are in GNUbase's entry alone: `project.xml` leaves the `destination` out, since DAWproject routes to
channels only.

`project.get`'s `sideChainInputs` has the loaded plugins with several side-chain inputs and the names of those, for the
lists that offer them (`ui::addSideChainChoices`); `plugin.sideChainInputsChanged` tells when they change.

In the render snapshot such a route is `RenderTarget::Kind::SideChain` or `RenderSend::sideChain`, each with its
`sideChainInput`. `graph::describe` connects the channel's last node, or the send's node, to the node that runs the
plugin with `port` that input's index; a plugin that doesn't run, as on a frozen track, takes nothing. The channel is as
wide as the plugin's channel for the panner. A send glides out of one plugin and into another as between channels.

## Presets (#72)

`plugin.presets` lists a slot plugin's presets: the presets its `plugin::Presets` extension reports (source `plugin`:
factory programs and format-native preset files, such as CLAP preset discovery providers and VST3 program lists) and
GNUbase user presets (source `user`) saved with `plugin.savePreset` in `Plugin Presets/<safe plugin id>/<name>` in the
settings folder, with the format's own preset file extension (`.clap-preset`, `.vstpreset`, `.aupreset`, `.fxp`,
`.state`). Each has its name, location, key, category, its factory, user and favorite flags, and the attributes it was
saved with (empty for plugin presets and for user presets saved without any). Presets belong to the plugin, so a
plugin's list is discovered once and cached by plugin id and the plugin file's modification time and size: the first
`plugin.presets` for a plugin starts a background job and answers `pending: true` with the user presets it knows
already, and `plugin.presetsChanged` with `plugin` announces when the cached list is ready. Creating a plugin instance
or loading a state into it never starts a discovery.

`plugin.setPresetFavorite` marks a slot plugin's preset as a favorite or removes the mark. The slot is an insert slot or
a hosted instrument's slot, and the preset is named as in `plugin.loadPreset`: a user preset by `name`, which must
exist, or a plugin preset by `source` `plugin` with its `name`, `location` and `key`, or by its name alone when the
plugin lists it. A plugin preset that the plugin does not list is refused. `favorite` true marks it and false unmarks
it, also one the plugin itself reports as a favorite, and `plugin.presets` returns the mark in each preset's
`favorite` flag. Favorites belong to the plugin and are kept in the user setting `plugins.presetFavorites`, not in the
project: an object from plugin id to a list of presets, each with its source, name, location, key and favorite flag.
`plugin.renamePreset` follows a user preset's favorite to its new name and `plugin.removePreset` drops it. Favorites
do not change the order `plugin.presets` lists presets in, so `plugin.stepPreset` steps in the same order; the preset
browser lists favorites first.

`plugin.savePreset` saves the live plugin's state with the preset state context as a background job; optional
`attributes` describe the preset (the Attribute Inspector): category, subCategory, style, subStyle, character, author
and comment, as text. Empty values are left out, saving replaces the ones the name had, and they are kept by preset
name in `Preset Attributes.json` in the plugin's preset folder, which `plugin.presets` returns with each user preset.
A parameter that automation or modulation moves is saved with its own value, as are those of copied settings and FX
chain presets: while the plugin saves, a block sends it its own values at its start (or a flush does when no block
runs) and it gets the signal's last value back afterwards ([modulators.md](modulators.md)).
Its completion command, `plugin.finishSavePreset`, stores the attributes, announces `plugin.presetsChanged` with the
slot and name, and the job's result has `name` and `file`. `plugin.removePreset` deletes a user preset, drops its
attributes and emits `plugin.presetsChanged` with the slot and name. `plugin.renamePreset` (`slot`, `name`, `newName`)
renames one, which keeps its attributes and stays the plugin's default preset, refuses a name another user preset of
the plugin has, and emits the event with the new name.
`plugin.loadPreset` loads either a user preset by `name` or a plugin preset by `name`, `location`, `key` and `category`,
as a background job: the command starts the slot instance's load on the command thread, the job waits for it, and
`plugin.finishPresetLoad` applies its result on the command thread in one undo step named Load plugin preset. It
replaces `slot.state`, clears the parameter values set with `parameter.set`, replaces the reported parameters and emits
`plugin.changed`; the command refuses the result if the slot now hosts another plugin or a newer plugin instance
(generation). The slot's plugin instance keeps the state, so it is not made again. A rescan the load asks for waits
until the load's job has run `plugin.finishPresetLoad` or failed, so the document takes the loaded parameters with the
load's undo step and a failed load doesn't hold rescans back.

**Undo and the plugin's own changes** (#2986). `Slot::state` (`Channel::instrumentState` for a hosted instrument) is the
state GNUbase stored last, which lacks what the plugin changed itself since, e.g. in its editor. A command that replaces
the settings (a preset load, step or paste, `plugin.compare`, `plugin.applyCompare`) therefore saves the running
plugin's state first and stores it as the slot's state before its undo step (`ProjectModel::keepLiveSettings`), with the
plugin's current value for every value set with `parameter.set` that the plugin changed since. So its undo gives the
plugin the settings it had right before the command. Undoing or redoing a step that didn't change a slot's state or its
set values leaves those as they are now, and one that set values changes only these (`applyPlugins` in `history.cpp`):
an older step doesn't know the newer ones, and putting them back would make a new instance of the plugin. Redoing one of
the commands above gives the plugin the settings it stored, also `plugin.applyCompare`, which left them as they were
(`ProjectChange::liveSettings`), and the plugin goes on as it is if it still has them.

## Step presets and copy/paste settings (#72)

`plugin.stepPreset` (`slot`, `direction` 1 or -1) loads the slot plugin's next or previous preset in the order
`plugin.presets` lists them, wrapping at the ends: the plugin's own presets first, then GNUbase user presets. With no
current preset, 1 loads the first and -1 the last; `plugin.loadPreset` and `plugin.stepPreset` make the preset they load
the current one, kept by the engine per slot and not in the project. A step is a background job through the same path as
`plugin.loadPreset` and finishes with `plugin.finishPresetLoad`, so it replaces the slot's state, parameter values and
reported parameters in one undo step named Load plugin preset; it refuses a missing or empty slot and a plugin without
presets. The step chooses its preset when its turn comes (see below), so several clicks on a button move on by one
preset each while the plugin still loads, and a step that fails leaves the current preset (#3044).

`plugin.copySettings` saves a slot's live plugin state with the duplicate state context as a background job into an
engine-side clipboard, not the project or undo; the job's result has the plugin id. `plugin.pasteSettings` applies the
copied state to another slot whose plugin is the same plugin, with the duplicate context, through
`plugin.finishPresetLoad`'s path: one undo step named Load plugin preset. It refuses a missing or empty slot, a
different plugin and an empty clipboard. Copying and pasting settings keeps no project or undo data of its own. A paste
called while a copy still runs, also of another slot, waits for it and pastes what it copied. If that copy fails or is
cancelled, the clipboard has what was copied before, which the paste uses, or nothing, and the paste's job fails.

## Default presets and A/B settings (#72)

`plugin.setDefaultPreset` makes a GNUbase user preset (`plugin.savePreset`) the default preset of a plugin id, and
`plugin.clearDefaultPreset` clears it; `plugin.defaultPresets` lists every plugin that has one with its `plugin`, `name`
and `file`. `plugin.setDefaultPreset` refuses a preset that doesn't exist. The defaults are the user setting
`plugins.defaultPresets`, an object from plugin id to user preset name, not project data. `plugin.insert` starts a new
slot of a plugin that has a default preset with the preset's state in the same undo step as the creation; a missing or
unreadable preset file leaves the slot at the plugin's defaults. A hosted instrument starts with its plugin's default
preset in the same way, in the undo step of the `track.add`, `instrument.createRack` or `channel.set` that loads it, as
the channel's `instrumentState`. `plugin.presets` marks the default preset with `default`. `plugin.removePreset` also
clears the default when it removed that plugin's default, and the commands announce `plugin.presetsChanged` with the
plugin id.

`plugin.compare` (`slot`) switches a slot between its A and B settings (reference manual pp. 565-566) as a background
job and returns its job. It saves the live plugin's state with the duplicate state context: on the first switch into
both banks, with the copy in B made active so edits after it change B, and on later switches into the bank being left;
it then loads the other bank's state into the running plugin and makes its parameter values active. A slot's `settingsB`
says which bank is active, and once there are two banks, the inactive bank's `otherParameters` lists the parameter
values it has on top of its state. The completion is one undo step named Switch plugin A/B settings that emits
`plugin.changed` and returns the slot; the job fails if the plugin cannot save or load its state, and an empty slot is
refused. Both banks' state and parameters are saved in native project data and in GNUbase's entry in DAWproject files,
with the reported parameter values the inactive bank had; a file's state from which a plugin is made again loads the
active bank's parameters as before. `plugin.compare` keeps a bank's parameters set with `parameter.set`, loaded with
`plugin.loadPreset` or changed by the host alike, and captures changes the plugin makes in its own editor through its
live state, so switching plays the settings of the bank it shows: a set value that the plugin changed itself since
counts as the plugin's (#2973).

For a hosted instrument, both A/B commands take the instrument channel's id as `slot` (reference manual pp. 982, 988).
The jobs emit `channel.changed` and return the `channel`. The inactive bank's state is saved as `otherInstrumentState`
alongside `otherParameters` in the native project data. Replacing the instrument starts its replacement in bank A.

The jobs that save or load a slot's settings (`plugin.compare`, `plugin.applyCompare`, `plugin.loadPreset`,
`plugin.stepPreset`, `plugin.savePreset`, `plugin.copySettings`, `plugin.pasteSettings` and
`channel.saveFxChainPreset`) run one after the other, so that each works on what the one before it left: the second
switch of a double click, or a preset loaded right after a switch. A command starts the saving and loading itself if the
slot has no such job; otherwise its job waits for the one before it and then runs the internal `plugin.beginSettings`,
which starts them. Copies and pastes also wait for each other, whatever their slots. What depends on the earlier jobs is
chosen at that point: the preset of a step and the settings of a paste. So a command that has to wait can't refuse a
plugin without presets, an empty clipboard or another plugin's settings; its job fails with the same message. A job
sends `job.progress` when its turn comes. One that is cancelled while it waits for an earlier job does nothing and ends as
cancelled when its turn comes. A load that has begun goes on to its end, so that the document has what the plugin has; a
cancelled copy leaves the clipboard as it was.

`plugin.applyCompare` (`slot`) applies the current settings to both banks (p. 564): a background job saves the live
state, and `plugin.finishApplyCompare` stores it and the active parameter values in both banks, in one undo step named
Apply plugin settings to A and B. A value set before the plugin changed it itself is replaced by the plugin's current
one. The active bank stays; a slot without banks gets both, with A active.

Below its parameters, a loaded slot's control panel has their modulation connections, and a parameter's context menu
assigns it to a modulator ([modulators.md](modulators.md)).

In the insert rack, a loaded slot's control panel has, after the Preset Management pop-up, Load Previous and Load Next
Program (`.insert-step`, `plugin.stepPreset`), the A/B switch and Apply Current Settings to A and B (`.insert-ab-apply`,
labeled A→B or B→A). The slot's context menu has Copy and Paste <plug-in> Setting (`.insert-menu-copy`,
`.insert-menu-paste`) and Remote Control Editor (`.insert-menu-remote-editor`, which opens the editor's window for the
plug-in, [remote-control-editor.md](remote-control-editor.md)). The Inserts header, the inspector section's and the one
on top of the section in a mixer strip and in the channel settings window (`.mixer-inserts-header`, p. 478), has a
context menu, `#inspector-chain-menu` or `#mixer-chain-menu`: Save FX Chain Preset... (`.insert-chain-save`, a name
dialog), Load FX Chain Preset (pp. 570-571) and Delete FX Chain Preset, the last two listing `channel.fxChainPresets`.

Tests: `tests/pluginpresets_tests.cpp` steps through a plugin's factory presets in `plugin.presets`' order and both
wraps, follows a preset loaded with `plugin.loadPreset`, steps into user presets after the factory ones, undoes a step
in one undo step, and refuses a missing slot and a direction other than 1 or -1; `plugin.copySettings` and
`plugin.pasteSettings` copy a slot plugin's state into the clipboard and paste it into another slot of the same plugin
in one undo step that undoes and redoes, and refuse an empty clipboard, missing slots and a different plugin
(`tests/pluginsettingsjobs_tests.cpp`: steps, copies and pastes called while an earlier job is held);
`plugin.setDefaultPreset`, `plugin.clearDefaultPreset` and `plugin.defaultPresets` store the default in
`plugins.defaultPresets`, apply it to a new slot in its creation's undo step that undoes and redoes, list the file,
refuse a missing preset, leave a cleared slot at the plugin's defaults, and drop the default when its user preset is
removed; `plugin.compare` switches a slot's parameter bank and its preset-loaded state bank between A and B in one undo
step each, restores both values and the active bank from a DAWproject file's GNUbase entry, and switches them again
after loading; a plugin that changes its own settings keeps the other bank's settings in the running plugin when
switching, with each bank's state loaded into the plugin; presets, copied settings and FX chain presets of hosted
and built-in effects and hosted instruments keep the own value of a parameter that modulation or automation moves,
also with the audio device running in simulated real time, and a lane step held while a preset saves reaches the
plugin afterwards; and a state load that changes an unsorted parameter list keeps a waiting value with its own
parameter.

## FX chain presets (#72)

`channel.saveFxChainPreset` (`channel`, `name`) saves the inserts of a channel with audio as a GNUbase FX chain preset
(Save FX Chain Preset, reference manual pp. 570-571), in `FX Chain Presets/<name>.json` in the settings folder, as a
background job whose result has `name` and `file`. It keeps the insert effects from top to bottom with their plugin ids,
names, bypass and active switches, the values set on their parameters and their live plugin states saved with the
preset state context, and the channel's `preFaderSlots` divider; not split outputs, side-chain connections or A/B banks.
`channel.fxChainPresets` lists the readable presets with name, file and plugin ids, and `channel.removeFxChainPreset`
removes one. `channel.loadFxChainPreset` (`channel`, `name`) replaces a channel's inserts with the preset's in one undo
step named Load FX chain preset, sets its `preFaderSlots`, leaves split outputs and side-chain connections off and
removes the automation of the slots it replaces; it refuses a missing or unreadable preset, an instrument in a slot
and a third-party plugin in the safe mode. It emits `channel.changed`, `automationLane.removed`, `plugin.removed` and
`plugin.added`, and returns the channel and its new slots.

## Editors (#69)

`plugin.openEditor` opens a slot's plugin editor as a background job and returns its job. The slot's plugin provides
its editor through the `Gui` extension; the proxy forwards each call over the control connection to the plugin in its
host process. `floating` asks for a floating window and `scale` is the UI scale, the user setting `ui.scale` by
default; the editor gets it multiplied by the plug-in's own factor, which `plugin.setEditorScale` sets
([plugin-editor-windows.md](plugin-editor-windows.md#scaling)). On success the job's
result and a `plugin.editorOpened` event carry the slot, the plugin's `name`, `floating`, `width`, `height`, `canResize`
and `shown` (false while the plugin hid its editor). The engine tracks the open editor of each slot: opening a slot
whose editor is already open is a no-op that calls neither create nor emits `plugin.editorOpened`, and its job's result
is the current editor. `plugin.closeEditor` hides and destroys the editor the same way, its job's result has the slot,
and it announces `plugin.editorClosed` with the slot; closing a slot with no editor open is a no-op without an event.
Both commands take effect, and announce their events, in the order they are sent, also when a client sends them without
waiting between: a slot's editor jobs finish one after the other. When a slot's plugin goes away (removal,
replacement, a host crash or a reload), the engine closes its editor and announces `plugin.editorClosed` once. Both
commands require the same plugin instance that made the request, as their internal completion commands check by plugin
id and generation.
`plugin.resizeEditor` resizes an open editor as a job on the plugin job thread: the plugin's `Gui` extension adjusts the
requested `width` and `height` to the nearest size it takes (`guiAdjustSize`), sets them (`guiSetSize`) and reports the
editor's size (`guiSize`) in its host process; the slot's tracked editor size follows what `guiSize` returned. It
requires the same plugin instance as its internal completion command checks, and fails when the slot has no plugin, its
plugin failed, its editor isn't open, the plugin has no editor, the editor cannot be resized or the plugin refuses the
size. The job's result and a `plugin.editorResized` event carry the slot and the resulting `width` and `height`.
`plugin.setEditorShown` shows or hides an open editor as a background job, in the same order as its other editor jobs:
`shown` asks the plugin's `Gui` extension to show or hide its window (`guiShow` or `guiHide`), asking for the state the
editor already has is a no-op without an event, and the job's result has the slot and `shown`. When the state changes
it announces `plugin.editorShown` or `plugin.editorHidden` with the slot, and it fails when the slot has no plugin, its
plugin failed, its editor isn't open, the plugin has no editor or refuses to show or hide it.
`plugin.setEditorScale` scales the editors of a slot's plug-in, or of the one with the id `plugin`, by a factor (`scale`,
0.5 to 4) on top of the UI scale, for every slot with that plug-in; `plugin.editorResized` announces the new size of the open ones, but an open LV2 editor
takes the scale the next time it opens
([plugin-editor-windows.md](plugin-editor-windows.md#scaling)). Hide Plug-in Windows
shows and hides the open editors with it, and Close All Plug-in Windows closes them with `plugin.closeEditor`
([plugin-editor-windows.md](plugin-editor-windows.md)).
`plugin.setEditorOwner` names the window of Kuhbeat's that the editors stay in front of on native Wayland, for all
slots, which the UI keeps up to date ([plugin-editor-windows.md](plugin-editor-windows.md#wayland)).
A plugin can ask its host for the same through `HostGui`: `guiRequestResize` updates an open editor's tracked `width`
and `height` and announces `plugin.editorResized` when they change, `guiRequestShow` and `guiRequestHide` change `shown`
and announce `plugin.editorShown` or `plugin.editorHidden` once each, and `guiClosed` closes the tracked editor and
announces `plugin.editorClosed`; it always destroys the GUI and hides it only when the plugin didn't report destroying
it itself. Requests for a slot without an open editor are ignored. A plugin that only has the other kind of editor than
`floating` asks for opens that one. The windows are described in [plugin-editor-windows.md](plugin-editor-windows.md).
`plugin.openEditor`, `plugin.resizeEditor`, `plugin.setEditorShown` and `plugin.closeEditor` address both a channel's
insert slots and its hosted instrument slot, whose slot id is the channel's id (#73): a hosted instrument's editor
opens, resizes, shows, hides and closes like an insert slot's, follows its plugin's visibility and closes once when
another instrument loads.
`plugin.saveEditorScreenshot` saves a picture of the open editor as a PNG file
([plugin-editor-windows.md](plugin-editor-windows.md#pictures-75)).

## What a plugin changes by itself (#2937)

A slot's `state` and a channel's `instrumentState` are what the plugin was made with or last loaded: they change only
when GNUbase loads a preset, a bank or an FX chain. What a hosted plugin changes by itself, such as a patch chosen in its
own editor, is in the plugin only. So these ask the plugin first: everything that writes the project or its tracks to a
file (`ProjectModel::asSaved`: saves, new versions, auto saves, templates, backups, track presets, exported tracks,
flattened arranger chains), `track.duplicate`, `channel.copySettings`, mixer snapshots, `mixer.saveChannels`, offline
renders (`mixdown.export`, freezing, render in place, also for the slots that it copies onto its new track), and plugin
and FX chain presets and copied plugin settings (see above).

- `SlotInstances::saveStates` saves the state of the hosted plugins as one job on the plugin job thread, with the
  project context. The audio thread takes no part in it. A VST3 plugin whose component has no state, such as a simple
  meter, saves its parameters' values in its place (`presetfile.h`), so it isn't outdated and loses nothing.
- Files, copies and offline renders, whose plugins are new instances, use what it returns. A render waits for
  it in its job, the commands on the command thread, also `track.renderInPlace` for the slots that it copies onto its
  new track, so that a save while it renders doesn't change them. They wait for 10 seconds at most
  (`Deadlines::states`), which includes what the plugin job thread does first, such as loading another plugin. The
  renders of one export or export queue all get what the plugins held when it started, and the files of one render in
  place or freeze what they held at the command, whatever is saved while they run (#3055): `PendingStates` keeps the
  states that its own job saved, and for a plugin that didn't save then what it had saved last. A state with the same
  bytes as the plugin's last one stays the same buffer, so many renders don't each hold a copy. Limit: each file of a
  render in place asks for the states itself, one right after the other, so a patch changed in a plugin's editor in that
  moment can fall between two of them. The renders of one export share one request, but each entry of an export queue
  makes its own, one right after the other too.
- They put it into their copy of the slot (`LiveState::store`), never into the project itself: the plugin isn't made
  again, there is no undo step, and undo doesn't put an older state into a plugin that went on.
- The values set with `parameter.set` that the plugin has are part of its state, so they are left out of the copy: the
  plugin may have changed them since, and a set value wins over the state when a plugin is made. Those that wait for
  the next block, as the device stopped, stay. So do those that a plugin whose slot is off got without a block
  ([parameters.md](parameters.md)), as the plugin reports them now: a VST3 plugin that can't be activated to take them
  has a state without them (`PluginSlot::deliveredParameters`).
- An edit that stops a plugin asks it before (`ProjectModel::keepStoppedPlugins`, #3038): when its track or slot goes or
  gets another plugin, when its track is frozen, and when its channel gets another format, which makes the plugin anew.
  The state goes into what undo restores and, if the slot stays, into the project, without an undo step of its own, so
  unfreezing makes the plugin as it was and a project saved while the track is frozen has the state. Undo and redo do
  the same (`ProjectModel::applyStep`): redoing an insert that was undone brings the plugin back as it was. The command
  waits for the plugin as a save does. An edit that a running render refuses stores nothing, and the plugin goes on; a
  refused preset load gives it its settings back (`ProjectModel::giveBackLiveSettings`).
- A parameter that an automation lane with points plays keeps its static value in the copy (`LiveState::automated`): the
  state has what the lane played last, while the lane's gaps, and the parameter once the lane stops reading, have the
  static one.
- A plugin that failed, can't save or doesn't answer in time has the state it saved last, or else the slot's own.
- A plugin that runs but didn't tell its state, as the time was up or saving failed, is outdated: `project.save`,
  `project.saveNewVersion` and `project.autoSave` list its slot in `outdatedPlugins`, and the project stays modified and
  due for an auto save. `project.backup`'s job lists it too, and doesn't open such a backup.
- A plugin that marks its state as changed (`HostState::markStateDirty`) makes the project count as modified
  (`project.revision`), through `audio.updatePlugins`. The revision doesn't advance, as the project is the same.

The built-in plugins are left out: the slot's parameter values are all they have.

## Status and events

A slot reports its plugin's status: `loading`, `active`, `inactive`, `failed`, `unavailable` or, without an open
audio device, `noDevice`. A plugin is `active` once the graph plays it: one that is made and activated stays `loading`
until `audio.updatePlugins` has built the graph with it, or longer when that restarts it for something set since its job
began, such as the side-chain input of a send added meanwhile (#3208). `plugin.changed` announces a slot whenever its
status changes:

- after `audio.updatePlugins`, which the engine runs when a plugin is ready, failed or asked to be restarted, when a
  scan found one that a slot waits for, or when a scan starts or ends without the plugin that a slot waits for;
- when the device closes or opens: `audio.setDevice`, `audio.set`, `audio.reset`, `audio.reconnect`, and a new
  project sample rate that the device follows. A device that goes away turns every slot to `noDevice`; one that
  returns with the same format brings back the statuses the slots had, and slots added while there was none are
  made. If one of these commands fails after it closed the device, every client still gets the events, as it does
  `audio.changed`. A new project sample rate reopens the device after the command that changed it, so its
  `plugin.changed` events, like its `audio.changed`, go to every client before that command's own events.

A plugin that the engine doesn't know makes its slot `failed`. Once a plugin scan finds it, the slot gets it, with the
state and the parameter values that the project has for it (#2939). So a project may open before the scan is done; the
slot is `loading` while a scan runs that may still find its plugin.

`plugin.move` to another channel emits `channel.changed` for both channels (by id), `plugin.changed` with the slot's
new channel and index, then `automationLane.removed` for the lanes of its parameters: the same events in the same
order as redoing the move, and as undoing it, which adds the lanes back. Within a channel only the order changes,
which `channel.changed` carries.

## Plugins that couldn't be loaded

A project may name plugins that aren't installed on this computer, or that don't start (#2933). `plugin.problems` lists
them, in slots and as instruments: slot, channel, track and its name (for an insert of an output bus the bus, 0 and the
bus's name), plugin id and name, `status`, and the `reason`:

- `missing`: this computer doesn't have the plugin, or no scan found it;
- `safeMode`: GNUbase runs without third-party plugins;
- `externalEffect`: no external effect of that name is set up;
- `failed`: the plugin couldn't be made or activated, with the `error` if there is one.

`settled` is false while the engine still loads plugins, a scan may still find one, or the project has plugins but no
audio device is open, as plugins load for a device. `plugin.problemsChanged` tells when to ask again: other plugins
couldn't be loaded, or all of them have been tried.

The project keeps such a plugin with its id, state, parameter values and automation, so saving it on this computer loses
nothing. A slot has its plugin's name; for instruments, whose channels have only the id, `gnubase.json` has
`instrumentNames`, the names by plugin id, and `project.xml` has them as `deviceName`.

`ui::PluginProblems` (`src/ui/pluginproblems.h`) follows the command for the UI. The insert racks give the slot's row the
class `not-loaded` and the reason as the tooltip of its name, the instrument rack does the same with its entry, and the
themes color both. After a project opened, `app::AppUi` waits until the engine has tried its plugins and then lists those
that couldn't be loaded, with the tracks that use them, in one notice (`ProjectFiles::showNotice`). A plugin that fails
later while it runs has a notice of its own ([plugin-recovery.md](plugin-recovery.md)).

## In the UI

`ui::InsertRack` (`src/ui/insertrack.h`) is the Inserts rack shared by the inspector's Inserts section, the mixer strips
and the channel settings window: a channel's slots, one row each. Each view has menus of its own in its document, named
after its prefix: `#inspector-effect-menu`, `#inspector-insert-menu`, `#inspector-preset-menu` and
`#inspector-chain-menu` in the inspector, and the same with `#mixer-` in the mixer and the channel settings window. The
chain menu, with the FX chain presets, is the context menu of the section's header: the inspector section's, or
`.mixer-inserts-header` on top of the rack in a mixer strip and in the channel settings window. The mixer hides the
Inserts section unless Set up Window Layout shows it (reference manual p. 477); the channel settings window shows it by
default. The mixer's strips of top-level input and output busses have the rack too (#2913, #3045), without the split row
and the quick control menu items, which need a track. Child busses, MIDI channels and VCA faders have no rack.

A click on an empty slot's name opens the effect selector, which lists the effects the plugin manager offers — the
built-in effects of `processor.list` and the third-party effects of `plugins.get` whose kind is effect, that are not
hidden and are in the active effect collection (not the instruments) — with a search field and favorites (the user
setting `ui.effectFavorites`), and sends the chosen one with `plugin.insert` at the end of the packed slot list when the
row is empty past the last plugin, while a loaded slot's selector replaces its effect in one undo step (`plugin.remove`
and `plugin.insert` in one `history.transaction`) and offers No Effect to remove it. The name and the edit button of a
slot with a built-in effect or an external one open its control panel, whose parameter controls send `parameter.set`; an
external effect's has the hardware's delay and gains ([external-hardware.md](external-hardware.md)). The step filter's
panel edits its 256 steps in a grid of patterns and steps, and the multi-effect's shows its modules, the controls of
each module's chosen type and eight faders for its curve points (docs/features/processors.md). For a hosted plugin the
name opens the plugin's own editor window ([#69](plugin-editor-windows.md)) and the edit button opens and closes it; if
the plugin can't open one, they open the control panel, as Switch to Generic Editor in the slot's menu does. Bypass and
Activate per slot send `plugin.set`, and a slot's context menu selects an effect for the slot or removes it. Its labels,
tooltips and selector text come from the string table (`inserts.*`), with plugin, parameter and track names as user data
([localization.md](localization.md)).

The effect selector lists the active effect collection in its order, with its folders as headers and its separators
(`src/ui/collectionmenu.h`, which the instrument selector uses too). A folder without an effect to show has no header, a
favorite is listed under Favorites instead of its place in the collection, and the external effects follow the
collection. A separator also marks the end of a folder before an effect that follows it, such as the effects that the
Default collection's entries don't name. Separators show only between two things to list, one at a time. A search keeps
the folder headers with a found effect under them and hides the collection's separators.

Beside each plugin's name a tag shows its format (#3165): CLAP, VST3, AU, LV2, FST or Built-in, so that a plugin
installed in several formats can be told apart. The instrument lists (Add Track, Add Rack Instrument, the inspector, the
track list, the instrument rack) and the Extensions menu show it too, and the Media Rack before the vendor. The search
and the order go by the name as before.

A click on an effect's star gives the focus back to the selector's search field.

A loaded slot's control panel, except an external effect's, which has no presets
([external-hardware.md](external-hardware.md)), has the Preset Management pop-up (`.insert-presets`) at its top; it opens
`#<prefix>-preset-menu`, which lists the slot's plugin presets with `plugin.presets` and refreshes itself on
`plugin.presetsChanged`: choosing a preset loads it with `plugin.loadPreset`, Save Preset... asks for a name in
`insert-preset.rml` (OK waits for a nonempty name) and saves the live state with `plugin.savePreset`, and Delete
Preset's submenu removes a user preset with `plugin.removePreset`. Preset names are user data, and the Delete Preset
entry is disabled while the slot has no user preset; the open menu follows user presets another client saves or removes.

The pop-up's Save as Default Preset... (p. 569) opens the same dialog with the name Default filled in, and saves with
`plugin.savePreset`'s `default`, which also makes the preset the plugin's default one: new slots of the plugin start with
it.

The field above the pop-up (`.insert-preset-field`) shows the preset that the slot loaded last (`plugin.presets`'
`current`), or No Preset, and opens the preset browser (pp. 564, 567): the dialog of the instruments' presets
(`instrument-presets.rml`, [instrument-rack.md](instrument-rack.md)) for the slot, which its attribute `slot` names. Its
Results list favorites first and filters by a search text and by the category and style attributes; its Favorite button
marks or unmarks the chosen hosted plugin preset with `plugin.setPresetFavorite`. It loads, renames and removes presets,
saves them with attributes and sets or clears the default one, and closes when the slot goes. Loading a preset keeps the
browser open and selects the loaded preset in the Results list; Revert to Last Setting (p. 568) loads again the preset
that was current when the browser opened, selects it too, and follows a renamed or removed preset.

Alt/Opt-click on a slot's Bypass sends `plugin.set` `active` instead (p. 547).

A loaded slot's split row sends `plugin.set` `split` (#638): its Split switch turns the split on with the two mono
tracks the L and R lists show — the first two of the offered ones while it was off, and the lists show them disabled
then — and off with `split: null`, and a list changes its side and keeps the other. The lists offer the project's mono
tracks, except the slot's own channel and the ones whose audio comes back to it (`routesTo` in `src/ui/mixer.cpp`),
which would close a loop; the engine refuses what is left (a loop through another slot's split, say). The row is hidden
while the slot is empty, and follows the slot: a removed destination turns the split off and the row with it.

The rack divides a channel's slots at `preFaderSlots` (reference manual pp. 477, 544): `.insert-divider` elements at
each gap between the rows (0 to 16) show the line at the divider's place, the rows above it have `.pre-fader` and those
below `.post-fader`. Dragging the divider sends `channel.set` `preFaderSlots` for the nearest gap, and a loaded
pre-fader slot's context menu has Set as Last Pre-Fader Slot (`.insert-menu-last-pre`), which sets the divider below it;
both are one undo step. The effect selector still inserts at the end of the packed slot list, below the divider unless
the divider is after every slot.

Dragging a loaded slot's name onto another slot moves the effect there (`plugin.move`, #2914), and with Alt (Option)
held at the release copies it (`plugin.copy`): within the channel or onto another strip of the same window, an output
bus's too. A line (`.insert-divider.drop`) shows the gap it will land in; below the last effect that is the next free
slot. Where nothing would change or can take it (its own slot, a channel with 16 slots, a strip without a rack) there is
no line, and the drop does nothing.

A loaded slot's control panel has the side-chain switch (Activate/Deactivate Side-Chaining) and Set up Side-Chain
Routing, shown while the plugin has side-chain inputs (`plugin.sideChainRouting`), and so does the instrument control
panel of a hosted instrument with side-chain inputs ([instrument-rack.md](instrument-rack.md)). The switch sends
`plugin.set`'s or `instrument.setSideChain`'s `sideChainEnabled`: it silences all side-chain audio and keeps the routes.
Set up Side-Chain Routing opens the Side-Chain Routing panel (`sidechain-routing.rml`, reference manual pp. 560-562,
996-997): the input selector, which marks with a rhombus each input that has a route, the switch, and every route into
the selected input as its own row, with its source's name, its type (Side-Chain Source, Output, Direct Route or Send),
and its enable switch, level and pre-/post-fader switch. A source row's enable switch, level, pre-/post-fader switch and
Remove send the slot's or instrument's whole source list; an output, direct route or send row is read-only there, and
every row's Edit Channel Settings opens the source channel's channel settings window. A drag of the level is one undo
step, and the rows keep their elements while the connections into the input stay, so a drag or an arrow key goes on and
a switch keeps the focus. Add Side-Chain Source offers the audio channels that can be a source of the slot
(`gnubase.ui.sideChainSources`, from `ui::routesTo`) and aren't sources of the selected input already, and adds one at
0 dB after its fader; a channel that plays into the input and is also a source has a row for each, and both connections
play: at 0 dB their sum is twice the signal's amplitude. The panel follows the project's changes, reading the project
again only when tracks, channels or routes change, and closes when its plugin goes. The same panel sets up the
side-chains of a channel strip's dynamics, opened from the strip's menu ([channel-strip.md](channel-strip.md)).

## Checks

- `tests/businserts_tests.cpp`: inserts on the main output bus before and after its fader and around the strip's
  sections; their latency with tracks, the metronome and another output, sample for sample and with 1 and 8 threads; an
  export against playback; the commands, events, undo and refusals on a bus; removing and replacing a bus; FX chain
  presets and mixer snapshots; saving, also from `project.xml` alone; render in place with and without Master FX; a
  side-chain source; `plugin.copy`; a split that a move turns off; that a new order is what plays; an input bus's
  inserts, their parameters' automation lanes and W writing, and that an insert's parameter changes with the bus's Write
  Automation, not a track's; and a recording through an input bus's inserts with their latency compensated by
  `adjustRecordLatency`. It also checks that a side-chain can't close a loop through an input bus's child, in either
  order.
- `tests/inserts_ui_tests.cpp` and `tests/inspector_tests.cpp`: the rack on a top-level bus's strip, and dragging
  inserts: the drop line, reordering, moving to another channel and a bus, copying with Alt, refused drops, undo.
- `tests/dawproject_tests.cpp`: a built-in device and plugins of every DAWproject format become slots from `project.xml`
  alone, with their states as `State` files that come back byte for byte after a save and load, also from a file without
  GNUbase's entry; the state of the state blob test plugin saved in this process and through a host process in every
  hosting mode, and a plugin this build doesn't have keeping its slot and state; an external state file is read only
  from inside the project's folder, not by an absolute path or through `..`; an instrument-role device on an audio,
  group or effect track is ignored, while an instrument track takes it.
- `tests/pluginstates_tests.cpp`: a plugin that changes its state in a host process without a parameter change, as an
  effect and as an instrument: the project counts as modified, saves, auto saves, new versions and backups have the
  state byte for byte, a value set before doesn't override it, and it neither is an undo step nor makes the plugin
  again; exports and duplicated tracks have it; a value that the plugin doesn't have yet is saved beside the state; a
  plugin whose host process is gone keeps the state it had; while the plugin job thread is busy for too long, saves
  report the slot and leave the project modified, and a backup isn't opened; and an automated parameter keeps its static
  value in the lane's gaps in exports, in saved projects and in duplicated tracks. Copied channel settings, snapshots,
  saved channels and a dry render's new track have what the plugin changed itself, and a recall keeps the slot and its
  automation; removed and undone plugins, those of frozen tracks and those of channels that change their format come
  back as they were, also in a project saved while the track is frozen. An edit or a preset load that a running render
  refuses leaves the slot, the running plugin and what it changed itself as they were. Every file of an export, an
  export queue and a render in place (of two tracks, of separate events and with the complete signal path, #3055) has
  the states from its start, though the plugin changes and the project is saved meanwhile.
- `tests/pluginslots_tests.cpp`: the states saved for one caller stay as they are when the plugin saves others later,
  also for a plugin that didn't save, and equal states are one buffer (#3055).
- `tests/plugincommands_tests.cpp`: `plugin.set` `split` sets, announces (`plugin.changed` as `plugin.get` describes
  the slot), undoes and redoes it, and turns off with null; both sides to one channel; refused destinations (unknown,
  stereo, MIDI, the slot's own channel, a loop through the destination's audio or another slot's split, whichever end
  is set last), a missing `right`; a removed destination clears the split; a format change away from mono on a
  destination is refused; the split is saved in the project and in a DAWproject file and loaded back, and a file's
  invalid ones (missing or non-mono channel, loop) are dropped.
- `tests/pluginslots_tests.cpp`: rendered through the dummy device, a split slot plays its stereo pair into two mono
  tracks, one side each, and silences its own channel (which would otherwise add its level where it plays), turning
  the split off gives the normal stereo back, and in `graph.get` the slot node feeds the two mono channels' nodes by
  mapped connections and no longer its own channel's; on a mono channel the split slot's node runs in stereo, its
  plugin is made again for two channels, and both sides of its output reach their tracks.
- `tests/inserts_ui_tests.cpp` drives the rack in the mixer window and the channel settings window: the Inserts section
  hidden in the mixer until Set up Window Layout shows it, the sixteen rows, the effect selector with its favorites and
  search, the effect chosen into a slot with its control panel open, a parameter typed into it, bypass, deactivate, the
  split row and the slot's context menu removing it; in the channel settings window the section shown by default and a
  loaded slot's effect replaced in one undo step; and a pseudo-localization audit of the rack, its effect selector, its
  Preset Management pop-up, its preset menu, its preset save dialog and its slot context menu. It also scans test
  plugins and checks that the effect selector lists the scanned third-party effect and not the scanned instrument,
  searches it, marks it as a favorite, inserts it, leaves it out while hidden or outside the active effect collection,
  and lists it again, and that the edit button opens and closes a hosted effect's own editor, or the control panel when
  its host process is gone. The effect selector shows a collection's order, folders and separators, also the Default's
  folders and the effects after them, with and without a search, and no separator without something to separate. A click
  on a star gives the focus back to its search field.
- `tests/pluginproblems_tests.cpp` loads a project whose effect and instrument aren't installed, reads `plugin.problems`
  before and after a device opens, while a scan runs and after it, and checks that saving and `track.import` keep their
  states, names and automation, and each reason. `tests/pluginproblems_ui_tests.cpp` checks the notice, also in pseudo
  mode and with a plugin in two slots of a track, the marks in the inspector, the mixer and the instrument rack, and
  that a project without such plugins shows neither.
- `tests/plugincommands_tests.cpp` (`channel.set divides a channel's insert slots between pre-fader and post-fader`):
  `preFaderSlots` starts at 16, `channel.set` changes it and announces `channel.changed`, slots report their `preFader`
  by index and new slots take the position of theirs, undo and redo restore it, values outside 0 to 16 and MIDI channels
  are refused, it is saved and loaded with the project, and files without it have every slot before the fader.
-  `tests/pluginslots_tests.cpp` (`a post-fader slot processes the channel after its fader, and the graph puts it after
  the channel node`): a limiter before the fader limits the signal and then the fader lowers it, while after the fader
  the fader lowers the signal below the ceiling first, and `graph.get` has the pre-fader slot before the channel node
  and the post-fader slot after it.
- `tests/inserts_ui_tests.cpp` also covers dragging an effect to another slot of its channel, below the last one and
  to another channel, copying it with Alt, an empty slot with nothing to drag and Alt-click on Bypass; and the preset
  browser field: saving, loading and renaming a preset in the browser, the field's name, Save as Default Preset, and
  the browser closing with its slot. Its browser test for the scanned test gain marks a factory preset a favorite and
  checks it is listed first, filters the Results by search text, category and style, keeps the browser open after a
  load, reverts to the preset selected when it opened and selects the reverted preset, and follows that preset renamed
  and removed. `tests/plugincommands_tests.cpp` covers `plugin.copy`, and `tests/pluginpresets_tests.cpp` the `current`
  preset, `plugin.savePreset` with `default` and preset favorites.
- `tests/inserts_ui_tests.cpp` (`the insert rack's Preset Management pop-up lists, loads, saves and removes a slot's
  presets and follows another client`): a loaded slot's control panel has the Preset Management pop-up at its top while
  the slot row has no presets button and an empty slot has none; the pop-up lists the scanned test effect's factory
  presets once discovery finishes, loads one into the slot, saves the state as a user preset through the name dialog and
  loads it back, and follows another client's save and removal while the menu is open; Delete Preset's submenu removes a
  user preset with `plugin.removePreset`, and the menu disables it again when none is left.
-  `tests/inserts_ui_tests.cpp` (`the insert rack divides pre-fader and post-fader slots, and its divider moves from a
  slot's menu and by drag`): the rack starts with the divider after slot 16, a pre-fader slot's context menu sets it as
  the last pre-fader slot (disabled on post-fader slots), the divider moves by drag in one undo step, and the rows
  change between `.pre-fader` and `.post-fader`.
- `tests/channelsettings_tests.cpp`, `tests/mixersnapshots_tests.cpp` and `tests/mixerfunctions_tests.cpp` check that
  copying and pasting channel settings, mixer snapshots and mixer channel files keep `preFaderSlots`.
- `tests/inspector_tests.cpp`: the inspector's insert rows turn a slot's split on and off with the Split switch and
  choose the two mono destinations with the L and R lists, which offer the mono tracks only; each change is one undo
  step, a destination whose audio comes back to the slot's channel leaves the lists, and a removed destination turns
  the split off in the row too.
- `tests/mcptools_tests.cpp`: an MCP client lists the built-in effects with `plugins.get`, inserts one with
  `plugin.insert`, waits until it is active, finds its Gain through `parameter.list`, sets it with `parameter.set` and
  renders the sine through it 6 dB lower. It then automates the Gain through a lane made with `automationLane.add` on
  the slot's target, with a step from 0 dB to -12 dB, and checks that the playback render follows the lane. At last it
  removes the slot with `plugin.remove` and undoes and redoes the removal.
- `tests/mcptools_tests.cpp` (`MCP clients scan a hosted test plugin, use its presets and editor, and automate it`):
  an MCP client scans a test format plugin file through `plugins.scan` and waits for `plugins.scanned`, inserts
  `test:gain` into a slot and waits until it is active, sets its reported Gain with `parameter.set` and renders the sine
  6 dB lower, lists and loads its factory presets and saves and loads a user preset through jobs, automates the Gain
  through a lane, and opens and closes the plugin host's fake editor through jobs and checks their events.
- `tests/mcptools_tests.cpp` (`MCP clients list, load, save, step and remove a hosted instrument's presets`): an MCP
  client scans the test synth and lists its two factory presets with its channel id as the slot; it loads one through a
  job in one undo step that undoes and redoes, saves a user preset with an attribute and finds it listed, loads the user
  preset by name in one undo step that undoes and redoes, steps from it round to the first factory preset, and removes
  it, checking the file and each `plugin.presetsChanged` event.
- `tests/mcptools_tests.cpp` (`MCP clients drive hosted effect and instrument editors and follow editor state`): an MCP
  client scans the test format's editor and synth plugin files, opens, resizes and closes the hosted effect's editor
  through jobs and checks `plugin.editorOpened`, `plugin.editorResized` and `plugin.editorClosed`; the plugin asks its
  host through `HostGui` to resize, hide, show and close its editor and the client follows `plugin.editorResized`,
  `plugin.editorHidden`, `plugin.editorShown` and `plugin.editorClosed`, sees that opening a hidden editor and closing a
  closed one are no-ops without events, and does the same for a hosted instrument slot by its channel id, whose editor
  closes once when another instrument loads.
- `tests/mcptools_tests.cpp` (`MCP clients create a standalone rack instrument with a hosted instrument and play MIDI
  into it`): an MCP client creates a rack return with `instrument.createRack`, checks its folder, name, instrument and
  that its MIDI track routes to the return's channel, plays a note on that MIDI track and gets the synth's pitch back in
  the audio and `midi.capture`, and adds another standalone return with `track.add`.
- `tests/mcptools_tests.cpp` (`MCP clients compensate a hosted instrument's reported latency`): the test format's
  latency tone and plain tone instruments play a steady tone on two instrument tracks panned apart; the client renders
  them through the dummy device and checks that both tones start and end at the same frames, the plain path delayed by
  the other instrument's 128 samples.
- `tests/instrumenthosting_tests.cpp`: renders a MIDI phrase of the test synth on an instrument track offline, in the
  tests' plugin factory (in process) and through the test plugin host in every hosting mode (shared, per vendor, per
  plugin and per instance), at 1 and 8 processing threads; all renders are bit-identical and match
  `tests/golden/instrument-hosted-synth.wav`. It also checks that a hosted instrument's parameter set through
  `parameter.set` survives a project save and load and renders the same output in process and every hosting mode, that
  its `instrumentState` blob is saved, loaded and renders the same, and that save writes it as an instrument device's
  state file under `plugins/` which a file without GNUbase's entry reads back. It also plays a MIDI track into a
  standalone rack return with a plugin instrument through the test plugin host, and checks that an instrument channel
  reports its instrument's latency, that a hosted instrument is initialized once, that `channel.set` and `track.add`
  refuse an unknown, effect or hidden plugin instrument, that a project save and load round trip keeps a plugin
  instrument id, and that exporting and freezing a hosted instrument track render its audio through the remote factory,
  and that freezing unloads its instrument slot; `instrument.createRack` accepts an offered plugin instrument, names the
  return after it, and refuses an effect, an unknown plugin and a hidden one. An instrument with three outputs plays
  the active ones on returns of their own, in process and through a host process: each return's level and first frame
  behind the instrument's latency, 1 and 8 threads, saving and loading, exporting a return alone, undo and redo,
  deactivating, refused output and routing changes, and removing the instrument. The tests solo a return of an
  instrument track and of a rack instrument played by a MIDI track, check returns inside a folder and duplicate it,
  exercise plugins that flag all outputs, none or another than the first as main, and refuse activating an output
  during a freeze. They also check multichannel freeze playback and saved files, and A/B compare and apply through the
  plugin host with parameter edits, undo, redo and a project round trip.
- `tests/plugincommands_tests.cpp` (`plugin.insert accepts a scanned effect plugin and follows its kind and
  selectors`): a scanned test effect is inserted with its name and undone; a scanned instrument, a hidden effect and
  every third-party effect in the safe mode are refused.
- `tests/pluginslots_tests.cpp` (`an effect slot's plugin comes from the remote factory, and built-in ids stay
  local`): an effect slot takes its plugin from the remote factory, while a built-in effect and a built-in MIDI effect
  stay local. (`a scanned VST3 latency effect in an insert slot renders sample-exactly and latency-compensated in every
  hosting mode`): the scanned VST3 latency test plugin inserted on a track delays its path by its reported latency,
  the graph compensates the other path, and the render matches the plain render delayed by that latency sample for
  sample in every hosting mode and at 8 processing threads.
- `tests/pluginslots_tests.cpp` (`a scanned CLAP analyzer plugin is an effect that can be inserted and passes its
  audio through unchanged`): a scanned CLAP analyzer with only the `analyzer` feature is listed as an effect, can be
  inserted, and passes its audio through unchanged.
- `tests/plugincommands_tests.cpp` (`plugin.set routes side-chain sources from other channels`): a side-chain source
  is set and announced, and `graph.get` shows its send coming from the source channel with the side-chain input listed
  apart from the audio inputs; it is undone and redone, saved in the project and in a DAWproject file and loaded
  back; a MIDI source and a level out of range are refused; the routing into the source and the side-chain into a
  destination that plays into the source are both refused as loops; null and an empty array turn it off; a file's
  source from a missing channel or one that would close a loop is dropped.
- `tests/plugincommands_tests.cpp` (`a side-chain source reaches a plugin's side-chain input in a mixdown`, `the audio
  engine renders a project with a side-chain from another channel`): a mixdown with the test format's side-chain
  plugin, whose output is what its side-chain input got, plays the source channel's signal and falls silent when the
  side-chain is turned off; the audio engine renders a project whose side-chain comes from another channel without
  closing a cycle.
- `tests/plugincommands_tests.cpp` (`a built-in effect's side-chain input takes its signal from another channel`): a
  built-in compressor and gate report their side-chain input through `plugin.sideChainRouting`; the compressor
  compresses a quiet destination by a loud side-chain source and not with its switch off, and the gate opens by the
  side-chain and stays closed with its switch off. `tests/effects_tests.cpp` (`a side-chain input drives the
  compressor's and gate's detection`) checks the cores' detection by the side-chain signal alone, and
  `tests/plugin_api_tests.cpp` (`a built-in effect's side-chain input is a port its plugin switches and uses`) checks
  the port, its `AudioPortsActivation` and the detector's switch while processing.
- `tests/plugincommands_tests.cpp` (`instrument.setSideChain routes side-chain sources into a hosted instrument`,
  `a side-chain source reaches a hosted instrument's side-chain input`): a hosted instrument's side-chain source is
  set, announced, undone and redone, saved in the project and in a DAWproject file and loaded back; `graph.get` shows
  its send from the source channel into the channel's instrument node (the channel source node when it has insert
  slots); MIDI sources, levels out of range, loops and the other checks match `plugin.set`; an empty array or null
  turns it off and another instrument clears it; a hand-edited source that is missing or loops is dropped; a mixdown
  with an instrument whose only audio input is a side-chain port plays the source channel's signal and falls silent
  with the side-chain off.
- `tests/sidechainroutes_tests.cpp` checks graph edges, refused loops and repeats, save and load, and what clears routes
  to inserts and instruments. It checks the input names, the separate rows for connections to the same input, summing
  an output and a source at unity, source and plugin switches, and how the switches survive undo, save, load and
  moves within a channel. It verifies audio at the routed level with one and four threads and in a mixdown.
  `tests/mixerwindow_tests.cpp` picks side-chain destinations in the mixer's lists, and each input of a plugin with
  several in the mixer's and the inspector's lists; `tests/audioconnections_ui_tests.cpp` checks the same entries in
  the Group/Effect output lists, picking another input, following another client's change and the side-chain switch of
  an insert or hosted instrument.
- `tests/sidechainroutes_tests.cpp` (`an output, a direct route and a send choose a plugin's side-chain input`, `a route
  plays into the side-chain input it chooses`): the graph edges, `plugin.sideChainRouting`, refused inputs and repeats,
  undo, save and load, linked channels and what clears the choice; and the level through a plugin that plays its two
  inputs at different gains, by an output, a direct route, an automated one and a send that moves between them. Its
  channel settings and snapshot round trips keep a send's input, and render in place and track import without settings
  copy an output's input.
- `tests/pluginhost_tests.cpp` verifies automatic activation of ports that default to off, switching with a restart and
  while processing, undo, and the constant mask a disabled side-chain receives. It checks that a refused request is
  retried and that a switch missed by a failed host is applied after reload.
- `tests/pluginhost_tests.cpp` (`a plugin's side-chain input is delay-compensated ...`): the test format's
  side-chain plugin adds its side-chain input to its main input. A latency plugin on the main path delays it, and the
  graph delays the side-chain source by as much; the output is the expected sum for the latency, in process and
  through a host process, and bit-identical at 1 and 8 threads.
- `tests/inserts_ui_tests.cpp` (`the effect control panel and Side-Chain Routing panel set an effect's side-chain`): the
  control panel's switch and the panel's switch set `sideChainEnabled` and keep the routes; the panel lists the input,
  adds a source, leaves it out of the add list, drags its level in one undo step and steps it with two arrow presses
  that keep the focus, changes its pre-fader and enable switches and removes it, and shows a second read-only row for a
  channel that also plays into the input, whose Edit Channel Settings opens its channel settings window; a fader on
  another channel doesn't read the project again; a pseudo-localization audit covers the controls and the panel and its
  rows.
- `tests/inserts_ui_tests.cpp` (`the Side-Chain Routing panel opens when a track has only its second quick control
  assigned`): a track with only its second quick control assigned leaves a gap in `project.get`'s quick-control list,
  and the panel still opens and offers its sources.
- `tests/instrumentrack_ui_tests.cpp` (`the instrument panel sets a hosted instrument's side-chain and opens the routing
  panel`): a hosted instrument's panel shows the switch, its Routing button and its context-menu item for a plugin with
  side-chain inputs, switches the instrument's side-chain, and opens the routing panel to add and list a source.
- `tests/pluginhost_tests.cpp` (`presets pass through a host process in every hosting mode`): the test gain plugin's
  preset list and loading a preset through a plugin host process in every hosting mode, and a plugin without presets
  having no preset extension.
- `tests/pluginpresets_tests.cpp`: `plugin.savePreset` writes a GNUbase user preset in `Plugin Presets` in the settings
  folder and announces it with `plugin.presetsChanged`, `plugin.presets` lists it and reports `pending` with
  `plugin.presetsChanged` when a plugin's discovery finishes, `plugin.loadPreset` restores its state through a job and
  updates the parameter values in one undo step that undoes and redoes, a missing user preset fails its job, a load is
  dropped when the slot's plugin instance changed meanwhile, 20 instances of a plugin cause one discovery and neither
  creating them nor loading a state discovers presets, a scanned plugin's discovery is cached by its file's modification
  time and size so unchanged stamps reuse it while a changed size or modification time discovers again, and
  `plugin.removePreset` deletes the preset and announces `plugin.presetsChanged`; invalid names and missing presets are
  refused. User presets keep the attributes they were saved with across sessions, leave empty values out, refuse an
  unknown attribute or a value that isn't text, replace the attributes when saved again and drop them when removed.
  `plugin.setPresetFavorite` marks user and plugin presets in `plugins.presetFavorites`, by identity or by a plugin
  preset's name alone, reports them in `plugin.presets`' `favorite` flag, unmarks them, and follows renamed and removed
  user presets, refusing a missing user preset, an unlisted plugin preset and an unknown source.
  `plugin.compare` switches A/B settings banks through a job in one undo step each, restores them from a DAWproject
  file, and loads the other bank into a plugin whose settings changed in its own editor. `plugin.presets`,
  `plugin.loadPreset`, `plugin.stepPreset`, `plugin.savePreset`, `plugin.removePreset`, `plugin.copySettings` and
  `plugin.pasteSettings` work on a hosted instrument slot whose channel id is the slot, loading and undoing its state
  and reported values in one undo step each; `plugin.renamePreset` keeps the preset's file content, attributes and
  default mark and refuses a taken name, and a hosted instrument that `channel.set` loads starts with the default preset
  in the same undo step; `channel.saveFxChainPreset`, `channel.fxChainPresets`,
  `channel.loadFxChainPreset` and `channel.removeFxChainPreset` save a channel's insert effects with their live states
  and settings in a JSON preset, list and remove it, apply it to another channel with its `preFaderSlots` in one undo
  step that undoes and redoes, and refuse invalid names, missing presets and MIDI channels. `plugin.applyCompare` puts
  the current settings in both banks in one undo step, keeps the active one, and keeps a plugin's own later change of a
  set value in both, also after saving and loading. A/B commands sent without waiting run one after the other, also
  while the plugin still loads, and so do a switch and a preset load, copy or FX chain preset after it. A switch keeps
  the values the plugin changed itself, and undoing a switch, an apply, a preset load, a step or a paste gives the
  plugin its own changes back, which undoing the steps before leaves too, and a hosted instrument its own after a preset
  load. Redoing an apply after undoing past it gives both banks what it stored.
- `tests/inserts_ui_tests.cpp`: in the inspector, the program buttons, Apply Current Settings, the context menu's Copy
  and Paste Setting and the Inserts header's FX chain preset menu, which a mixer strip and the channel settings window
  have too.
- `tests/pluginhost_tests.cpp` (`the gui extension reaches a plugin in every hosting mode`): compares every `Gui` call
  in process and through a host process in every hosting mode, including window handles and a host crash with the
  editor open.
- `tests/pluginhost_tests.cpp` (`plugin.openEditor, plugin.resizeEditor and plugin.closeEditor drive an editor in every
  hosting mode`): opens, resizes, shows, hides, opens again and closes the test format's fake editor through the
  commands in every hosting mode, checks the job results and the `plugin.editorOpened`, `plugin.editorResized`,
  `plugin.editorShown`, `plugin.editorHidden` and `plugin.editorClosed` events, that opening again answers the resized
  size, that showing or hiding it again is a no-op without an event, and that resizing or showing a closed editor fails;
  it also checks that a host crash while the editor is open closes the editor and leaves GNUbase running.
- `tests/pluginslots_tests.cpp` (`resizing a slot's editor updates its tracked size and requires an open editor`): the
  engine's slot instances track a resize, opening the editor again answers the resized size, and resizing after close
  or after the plugin failed fails with the matching error before any `Gui` call reaches the editor.
- `tests/pluginslots_tests.cpp` (`showing and hiding a slot's editor updates its tracked shown state`): showing and
  hiding call `guiShow` and `guiHide` once each, asking for the current state calls the plugin not at all, and a closed
  editor or a failed plugin fails with the matching error before any `Gui` call.
- `tests/pluginhost_tests.cpp` (`plugin editors follow their slot's plugin in every hosting mode`): checks that
  opening an open editor answers the current state without an event and closing a closed one is a no-op without an
  event, that open then close and close then open sent without waiting take effect in that order, and that removing
  or replacing the slot's plugin, a host crash or a reload closes the editor once, in every hosting mode.
- `tests/pluginhost_tests.cpp` (`a plugin's editor requests resize, show, hide and close its editor`): the test
  format's editor plugin asks its host through `HostGui` to resize, show, hide and close its editor in every hosting
  mode; the engine tracks the resized size and shown state, announces `plugin.editorResized`, `plugin.editorHidden`,
  `plugin.editorShown` and `plugin.editorClosed`, ignores requests for a closed editor, destroys the GUI whether or
  not the plugin reported destroying it itself, and lets it open again afterwards.
- `tests/pluginslots_tests.cpp` (`a plugin reporting its editor destroyed still gets the GUI destroyed without a
  hide`): `guiClosed(true)` reaches the plugin as a destroy without a hide, and reopening the editor works.
- `tests/pluginhost_tests.cpp` (`a checked plugin checks the gui extension`): `CheckedPlugin` allows `Gui` calls on the
  main thread after `init` and refuses and reports every call on the audio thread.

## Not yet

- Recalling a mixer snapshot makes a hosted plugin again whenever its state differs from the saved one, also if only an
  automation lane moved its parameters since.
- A plug-in can't open its own editor: `IComponentHandler2::requestOpenEditor` is refused. What else is left for the
  editors' windows is in [plugin-editor-windows.md](plugin-editor-windows.md#not-yet).
- An instrument slot hosts a plugin instrument already (#73), with its parameters, state, presets, automation
  and further outputs wired; its A/B settings are not in this slice.
- Built-in instruments take no side-chain input, as the reference manual has them: its chapters on the sampler track
  (pp. 711-738) and on the drum machine (pp. 931-980) name none, and the option it shows for an instrument (p. 988) is
  for the instruments that support one, its example (p. 997) a separate synthesizer with an audio input in its
  oscillator mix, which the sampler and the drum machine have no counterpart to. Hosted instruments bring their own
  side-chain inputs (#2521, #2620, #3234). There are no built-in modulation or filter effects to give one to either; an
  effect that is built later brings its own. Auto gain for the EQ is not part of #74.
- Render in place from a point inside the strip (`source`, `inserts`, `strip` or `panner`, render-in-place.md) stops
  before post-fader slots, so a channel with post-fader slots renders without them there; a full mixdown includes them.
- There are no preset key commands. The built-in instruments keep `instrument.loadProgram`, `instrument.presets`,
  `instrument.savePreset` and `instrument.loadPreset` for their programs and sounds.

## Files

In a DAWproject file, each slot is a device in its channel's `Devices`: a `BuiltinDevice` for a built-in processor,
and a `Vst3Plugin`, `ClapPlugin`, `AuPlugin` or `Vst2Plugin` for a plugin of another format, its `deviceID` the
plugin's id without the format prefix and its `deviceName` the slot's name. A built-in device has a `RealParameter`
for each parameter set on it, with the unit DAWproject requires: dB `decibel`, Hz `hertz`, s `seconds`, %
`percent`, and `linear` for the others, such as milliseconds and plain numbers. The device's `State` element refers
to the plugin's state file in the container, under `plugins/`: the format's own preset file (`.vstpreset` for VST3,
`.clap-preset` for CLAP, `.aupreset` for AU, for FST `.fxb` with all programs or `.fxp` with one), and `.state` for a
built-in processor's blob. The state is always embedded, as DAWproject requires, and a plugin this build doesn't have
keeps its slot and state, so saving the project again doesn't lose it (#72). An external state that another application
wrote is read only from the project's folder, by a relative path without `..`, so that a project can't copy a file from
elsewhere into its next save. GNUbase user presets are the same format files, in `Plugin Presets` in the settings
folder rather than the project container. FX chain presets are JSON files in `FX Chain Presets` in the settings folder:
`version`, `preFaderSlots` and `slots` as the project's GNUbase entry stores a slot without its id, split, side-chain
connections or A/B banks, each with its live plugin state in base64.

The pre-/post-fader divider of a channel's or bus's inserts is in GNUbase's entry only, as `preFaderSlots`;
DAWproject's `project.xml` has no property for it, so a file read from `project.xml` alone has every slot before the
fader. A hosted plugin instrument is a device of its channel with `deviceRole="instrument"` and the same state file
under `plugins/`, named after the channel's id, which is its slot id.
