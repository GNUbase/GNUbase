# Modulators

A modulator (#187, reference manual pp. 1049–1077) makes a signal, such as an LFO's, that moves parameters of its track:
the fader, the pan, a send's level, the channel strip, a plugin's or the instrument's parameters, or the parameters of
another modulator of the track. A track with an audio channel has up to 8 (p. 1070).

## Commands

| Command | What it does |
|---|---|
| `modulator.types` | The types with their parameters: key, name, range, default, unit and the names of a choice's values |
| `modulator.list` | A track's modulators, or all, with their settings and connections |
| `modulator.add` | A new modulator of a type on a `track`, with `connections` if given, or a `copy` of one without its connections (Duplicate) |
| `modulator.set` | Its name, bypass, place, parameters, a shaper's nodes and the track whose notes trigger it |
| `modulator.compare`, `modulator.applyCompare` | Switch its A and B settings, or apply the current settings to both |
| `modulator.stepPreset` | Loads the preset after the one it loaded last of its type, or before it (Load previous/next Program) |
| `modulator.remove` | Removes one, or all of a track |
| `modulator.connect` | Connects it to a parameter (`target`), with `depth`, `bipolar` and `bypass` |
| `modulator.setConnection`, `modulator.disconnect` | Change and remove a connection |

Each change is one undo step and emits `modulators.changed` with the whole list, as undo and redo do. `project.get` and
GNUbase's entry of the project file have the list as `modulators`; files from before it have none. A modulator has A and
B settings (pp. 1066, 1069): `modulator.compare` switches between them, starting B as a copy of A on the first switch,
and `modulator.applyCompare` copies the active settings to the other bank. `settingsB` says which bank is active, and
`modulator.list` and the project file carry the other one in `otherParameters` and a shaper's `otherNodes`; presets hold
the active settings only. The modulators are copied with their track (`track.duplicate`, `track.export`, `track.import`,
`track.savePreset` with `track.loadPreset` and `track.addFromPreset`), connected to the copies' plugins, and a
side-chain source that would close a routing loop is left out; a duplicate keeps a trigger track that wasn't duplicated
with it. A plugin that goes takes the connections to its parameters along, and a track, or a folder's group channel, its
modulators.

A target is what `parameter.list` returns, of the types `volume`, `pan`, `panLeft`, `panRight`, `sendLevel`, `strip`,
`instrument` and `plugin`, or `{"type": "modulator", "modulator": id, "parameter": key}`. Switches such as mute, and the
strip's switches, slopes and band types, aren't modulated.

## Types

- **LFO** (p. 1049): sine, triangle, saw, pulse, ramp, log, S & H 1 and S & H 2, each changed by Shape as the manual
  says: harmonics, a trapezoid, the saw's top from the start to the end, the pulse's width, silence before the ramp, the
  curvature, and ramps between the held values.
- **Step Modulator** (p. 1052): 1 to 32 levels (`step1` to `step32`), one per cycle of its speed, with ramps on the
  rising, falling or all edges for Slope Amount of a step. Phase is a part of the whole sequence. Reversing and shifting
  the steps is a client's `modulator.set` of the levels.
- **Random** (p. 1054): Steps, Smooth (a line through random values) and Drift (each value near the last), by Speed.
- **Shaper** (p. 1055): an envelope of 2 to 32 `nodes` (position, value, and the curve of the segment after it), looped
  or, with `loop` 0, played once per retrigger. The last node has the first one's level, as the two are linked.
- **Attack Decay** (p. 1057), with Curve and Skew; **Morph LFO** (p. 1058), a blend of two waves; **Wavefold LFO**
  (p. 1059); **Macro Knob** (p. 1060); **Crossfader** (p. 1061), a blend of two inputs, and **Sample & Hold** (p. 1062),
  which takes its input once per cycle: other modulators are connected to these inputs.
- **Envelope Follower** (pp. 1051-1052): a control signal from the envelope of its audio input. Attack and Release (ms)
  smooth the level, only levels above the Threshold (dB) are processed, and the Gain scales the output. The input is the
  side-chain signal while side-chaining is on, else the played-back audio of the modulator's own track (p. 1051).

The **side-chain input** of the Envelope Follower and the Sample & Hold (pp. 1075-1076) is a list of sources, each a
send from a channel at a level in dB, before or after that channel's fader, summed in their order (`sideChain` of
`modulator.set`, null or empty for off; only these two types take one, and a MIDI channel or a routing loop is
refused). In the render graph each source is a side-chain send node into the channel's own first node, at the port of
the modulator's place among the channel's modulators, past the hosted instrument's side-chain inputs (the ports below
`g_maxSideChainInputs`), and the player reads it there (`ModulationPlayer::process`'s sideChain buses): with one, the
Sample & Hold takes the side-chain signal once per cycle instead of its Input parameter (p. 1062).

`syncMode` chooses `frequency` or `note`, from 4/1 to 1/32, straight, triplet and dotted. `retriggerMode` is Free, Sync
to Project Start, where the phase is the project position's in note values, so that playback from anywhere plays the
same, or MIDI for the LFO, the Step Modulator and the Shaper (p. 1077): the start of each note that `trigger`'s parts
play, a MIDI or instrument track, or the own instrument track's, restarts it at Phase, or at a random one. `retrigger`
restarts it when it is switched on, and `hold` freezes its output while its cycle goes on, also where a note restarts
it.

The trigger track's notes restart it also while the track is frozen or another track's solo silences it, and in renders
of the modulated track alone; not while the trigger track is disabled or its mute button mutes it.

## How it plays

The snapshot's compiler gives each channel its modulators that aren't bypassed (`RenderChannel::modulators`), and
`channelAutomation` turns them into a `ModulationPlan`, which comes to the audio thread with the channel's automation.
After `AutomationPlayer::play` made the block's parameter events, the channel's `ModulationPlayer`
(`src/engine/audio/modulation.h`) takes out the events of the parameters that are modulated, follows the values they
set, and puts events with the moved values in their place, every 64 frames: an unmodulated parameter costs nothing, and
static values, automation curves and their jumps all are what the signal moves. What a modulated parameter has without
its modulators is what is saved, also for a hosted plugin, whose state holds where the signal moved it last. A value is

    value + depth * signal * (maximum - minimum)

kept in the parameter's range, with a signal of 0 to 1, or -1 to 1 with `bipolar`; connections to one parameter add up.
The fader's parameters, the sends' levels and the pre gain glide from step to step, the others jump, as with automation:
a plugin that interpolates between parameter changes (`PlayedLane::interpolates`) gets a hold point before each jump.
The volume's and the pre gain's range is that of the linear gain, from silence for the fader and a send and from the
pre gain's bottom for the pre gain (`automationgain.h` has the rule that automation, the snapshot and the range a
connection shows use). The modulators run in their order; a connection to an
earlier one takes effect a step later, so loops between them are harmless. Random values come from the modulator's id
and its cycle, and nothing depends on another thread, so renders are bit-identical for any number of processing threads.

The player keeps the signals of the last steps. Where a parameter's audio arrives late, behind a plugin with latency or
on a channel fed through one, the parameter gets the signal from that many frames ago (`AutomationDelays`), so that it
moves the same audio as without the latency.

The modulators run before the source node renders, so that the automation of an instrument's parameter meets the
modulation of it in the same block, whatever the block size. Only an Envelope Follower without a side-chain source
waits for the source, to hear what its track plays (p. 1051): it runs after it rendered, together with what it moves.
The audio it hears is already late by the source's latency, so its targets behind the source get the signal with
`delays.pre` less. If such a follower moves its own instrument, a delay is unavoidable: those events go to the source
with the next block, a fixed delay of one block, which the device's block size fixes for the graph.

A track frozen with its inserts has the modulated pre section and pre-fader slots in its freeze file: their parameters
aren't modulated again.

When the last connection to a parameter goes, the new automation sends the parameter's own value again, and the player
one that only the plugin knew (`PlayedLane::reported`).

A value that a hosted plugin changes itself, with a preset or a knob in its editor, is what the modulator moves from then
on: the plan's reported value changes without the channel's lanes going out again (`ModulationPlan::sameButReported`).
As the plugin's parameter no longer has the value sent last, also where the own value is the same, the player sends the
moved one again whenever the plugin's `settingsSerial` says so: after a state or preset load, during which it sends none
(so the preset's own values are read), after the plugin changed the parameter itself or got its set value, and to an
instance made again after its host crashed. A processor that only reports the values a block gave it changes nothing, but
the plugin's own change back to an earlier one, as by a mod wheel mapped to the parameter, does
(`PluginSlot::repeatsGiven`). When a plugin has its values read again (`HostParams::rescanParams`), a modulated
or automated parameter keeps its own value if the value read is the one the slot last gave it. A block that runs while
the rescan reads makes the two differ without a plugin change, also because it notes a value as given before the plugin
gets it: where they differ, the slot reads that value again until no block overlapped the read
(`PluginSlot::readBetweenBlocks`, #3189), and takes it for unchanged if it finds no such moment within half a second. A value
that then still differs is the plugin's own change, such as a preset it loaded and told only by asking for a rescan, and
becomes its own. Presets saved with `plugin.savePreset`,
copied settings (`plugin.copySettings`) and FX chain presets (`channel.saveFxChainPreset`) hold the own values of
parameters that automation or modulation moves: while the plugin saves, a block sends those values to it at its start
(or a flush hands them over when no block runs, excluding a block meanwhile), withholds the signal's values for them
and gives the last one it withheld, or the value from before, back afterwards, for built-in and hosted effects and
hosted instruments alike. The A/B bank that `plugin.compare` leaves, and the one `plugin.applyCompare` fills, get the
own values of modulated and automated parameters beside the live state, as a saved project does.

As in the reference (p. 1049), modulation isn't written as automation.

## Presets

A modulator preset (pp. 1066, 1074-1075) is a file `name.modpreset` in `Modulator Presets/<type>` in the settings
folder, with the type and the settings (parameters by their keys, a shaper's nodes), not the connections.
`modulator.savePreset` writes one (with `default` also making it the type's default preset), `modulator.presets`
lists a type's, `modulator.loadPreset` applies one to a modulator of the same type in one undo step,
`modulator.removePreset` deletes one, and `modulator.setDefaultPreset`, `modulator.clearDefaultPreset` and
`modulator.defaultPresets` keep the default preset of each type in the user setting `modulators.defaultPresets`,
which `modulator.add` applies to every new modulator of the type (p. 1075). `modulator.stepPreset` loads the preset
that follows the one a modulator loaded last of its type, or the one before it with `direction` -1 (Load previous
Program and Load next Program, p. 1069): the first, or the last with -1, while it loaded none yet, and around from an end
of the list to the other. `modulator.loadPreset` and it remember that preset per modulator, outside the project and its
history, and a project that is made or loaded starts over, since its modulators have the same ids. They change no
project or history but the one that loads, and emit `modulator.presetsChanged`.

## User interface

The Modulators tab (pp. 1064-1067, `ui::ModulatorsPanel`) is a panel of the lower zone; `window.modulators` from the
Project menu or a key command shows or hides it, and `window.modulatorsWindow` opens it in a window of its own, as does
the button at the end of its toolbar, which there brings it back into the lower zone. The toolbar also has Keep track
(pins the shown track instead of following the selection, until another project is opened), Activate Track, Read and Write Automation of the track as the
inspector has them, Bypass All Modulators of Track and Remove All Modulators of Track (one undo step, as one
`history.transaction`). The track's modulators fill the slots from the first on, without gaps, and the first empty slot
shows the types as tiles.

A slot shows its modulator's type, whose label drags it to another slot, which changes its place in the signal chain and
keeps its connections, or out of the panel, which removes it (pp. 1072, 1077): the slot that the drag would drop it on
takes `.modulator-slot.drop-target`, the modulator fades while the
drag takes it, and a release over any other part of the panel changes nothing, or on a slot behind the last modulator,
which changes nothing either. Its name field keeps the mouse for its text selections. A drag to another slot and a
removal are one undo step each. A control panel's label doesn't drag: its window has one slot, and a drag out of that
small window would remove the modulator at a slip, which the manual leaves to the tab and the Modulators window (p.
1077). Beside the type, a slot shows its modulator's bypass, name, waveform display, parameters and connections. The
waveform display (pp. 1053-1056) draws what the modulator plays over one cycle of its speed, four cycles for Random, the
`waveform` that `modulator.list` gives, with a node for each step of a Step Modulator and for each of a Shaper's
envelope nodes, and it is the graphical editor of those two. Their curve is drawn from the editor's own steps and nodes,
without the phase the engine plays them with, so that the nodes and the steps are where the curve is and a drag shows
before the engine answers. An Envelope Follower shows no curve, its envelope being the audio it hears, and neither does
a Sample & Hold with a side-chain source, which plays its input instead of its Input parameter. The display keeps its
height inside a slot whose contents are taller than the slot. What it changes goes in one `modulator.set`, each press
and its drag one undo step.

A Step Modulator's steps are a click away from a level and a drag away from another, Ctrl/Cmd-click resets a step to 0,
Shift-Ctrl/Cmd-click resets all of them, Shift-drag moves all of them by as much, Alt-drag draws a ramp over the steps
it crosses, one step taking the mouse's level, and Shift-Alt-drag draws a ramp that comes back at the other end of the
sequence, so that the ramps at its beginning and its end are symmetric (p. 1054). The curve also draws the ramps that
Slope and Slope Amount give the steps as the engine plays them: a step starts at the level of the step before it and
reaches its own over the first Slope Amount of it, where Slope says that its edge rises or falls, and at once otherwise.
A press changes nothing with Shift, and a press and its drag go from the levels they found: a step that was clipped at 0
or 1 gets its difference back when the drag returns, a ramp drawn back gives the steps it no longer crosses their levels
again, and every level the gesture changed goes to the engine with each step of it, since `EngineBinding::sendStep`
keeps only the newer one.

Under the graph sit the tools of the two editors (pp. 1053-1055). Snap to Grid, which both have, gives a step's level in
twelfths of the range and puts a node that a double click adds on one of the Shaper's grid lines; a node that is dragged
still goes in between them. A Step Modulator's Reverse turns the order of the steps around, and Shift Left and Shift
Right move the pattern by one step, the first around to the last and the last around to the first. A Shaper's Grid
Resolution is the number of vertical lines over its envelope, 3 at first and 0 for none, and its curve type buttons
(ADSR, Ramp Down, Ramp Up, Ducker, Swell, Sweep, Bowl and Flat) put that shape into the envelope as nodes, which its
nodes and segments shape further. Each of these is one `modulator.set` and one undo step. The panel's modulators share
Snap to Grid and the Grid Resolution, as the manual's waveform displays share their time frame; they stay in the panel,
not in the project.

A Shaper's nodes are dragged, a double click adds one or, on a node, deletes it, a drag on the curve bends the segment
there, Shift makes a drag finer, Ctrl/Cmd keeps it to the time axis and Alt to the level axis (pp. 1055-1056). A segment
bends by its own rise as a curve point's handle does in the event display, so a falling segment bends the way the mouse
goes, and a level segment has no rise to bend. Ctrl/Cmd-click on the curve makes the segment straight again, and lets
the segment go: the mouse's first movement, however small, would bend it again. A node keeps a small gap to the ones
beside it, which the engine needs to tell them apart, and stays where it is while they are closer than that; the first
and the last node keep the ends of the cycle with their levels linked. The lines of Grid Resolution are drawn behind the
curve and the nodes (`.modulator-grid-line`).

Its Functions menu has Remove, Replace by
(removes it with its settings and connections and adds one of the type in its place, one undo step), Duplicate, Move to
another slot, Copy and Paste Setting between modulators of a type (`modulator.set` with the parameters and nodes that
`modulator.list` gave), the presets, Switch to A Setting/Switch to B Setting, Apply Current Settings to A and B
(`modulator.compare`, `modulator.applyCompare`), and Open in Separate Window. A value field's drag, wheel turns and
arrow keys are one undo step (`EngineBinding::sendStep`). A refused change shows in the toolbar's message and the real
state comes back.

A connection shows, in its row,

- its destination, whose name opens the list of destinations: Learn Parameter, the track's parameters that
  `modulator.connect` takes and the parameters of the track's other modulators;
- Open for a parameter of an effect, the instrument or a modulator (Open Destination, p. 1067): the plugin's own editor,
  or the control panel for what has none, a built-in effect's in the channel settings window;
- the destination's own value before modulation, which is read with `parameter.get` after each undo step and set with
  `parameter.set` or, for a modulator's parameter, `modulator.set`;
- the range that the connection can move that value over (p. 1067): the lowest and the highest value, which only show
  and which `modulator.list` gives as the connection's `lowest` and `highest`, from the own value, the destination's
  range and the connection's depth and polarity — a unipolar connection only adds, a bipolar one moves the value
  either way, and both ends stay in the destination's range. For the fader's volume, a send's level and the strip's
  pre gain the depth moves the linear gain and not the decibels, as it plays (below), so both ends come back in
  decibels: -6 dB with a depth of 0.25 plays up to 0 dB, and -6 dB with a bipolar depth of 0.25 down to about -52.5 dB.
  The engine works that out, so the fields follow its answer, not a formula of the panel's, and it says beside the
  two ends the own value that they were calculated from, the connection's `value` in `modulator.list`. The panel
  reads the list again when `parameter.get` answers another value than that one, or when the connection has no
  range yet, which a destination of a hosted plug-in that has not reported its parameters yet has none of: its
  value comes first, and the two ends with the list that follows;
- the depth, polarity, bypass and removal.

Add Connection opens the same list with learn mode on already (p. 1066): the first parameter of the track that is moved,
as `automation.touched` tells (the channel strip's pre, equalizer and dynamics settings too), or a parameter of another
modulator that is moved in the panel, becomes the destination. Another click on the lit button cancels it.

The side-chain pane shows every source as its own row, with its source, track type, meter, level, pre-fader, Edit
(Channel Settings) and one to remove it, and one to add another (eight at most); switching side-chaining off and on
keeps them.

**Control panels** (p. 1068): Open in Separate Window and Open Destination open one modulator in a window of its own
(`resources/ui/modulator-panel.rml`), the same view with one slot and without the track's tools, whose toolbar also
switches and applies its A/B settings, loads the preset before and the one after the last one loaded, opens the preset
browser, and shows the event received indicator (p. 1069). The indicator lights at the note-ons and controllers of the
track that triggers the modulator, or of the modulator's own as an instrument track, which `meter.get`'s `midiActivity`
follows through `ui::MidiActivityLights`, as the instrument panels' indicators do: an audio track's own MIDI input says
nothing of what reaches the modulator, so it lights nothing. The preset browser is the presets of the modulator's type
over the panel: a click loads one, which closes it, and Close leaves them as they are. It lists the type's presets again
after one is loaded from it or by the programs, which read their lists anew, and it says that the type has no presets
only once a list has been read. The panel closes with its modulator or project.

**Assign to Modulator** (p. 1072, `ui::ModulatorMenu`) is in the context menus of the parameters: the fader, pan, send
levels and the channel strip's knobs in the mixer, the channel settings and the inspector, and the parameters on the
control panels of effects and instruments. It adds a modulator of a type that is connected to the parameter, one undo
step with `modulator.add`'s `connections`, or connects one that the track has. The menu's other item, Pick for MIDI
Remote Mapping, is in [controller-surfaces.md](controller-surfaces.md).

**The inspector's Modulators section** (pp. 475-476, 1068): a track whose channel takes modulators has it in the
inspector (`[section=modulators]`, `ui::ModulatorSlots`), which lists the track's 8 slots. A used slot shows the
modulator's name, which the tab lets the user change (`data-i18n-user`), and its Bypass button, whose short text
`inserts.bypassShort` the tab's slots have too; a click on the name opens the modulator's control panel
(`ModulatorActions::openModulator`) and a click on the button switches it off and on with `modulator.set`, taking the
state the button shows, so that two clicks before the engine answers end where they began. A click on a free slot lists
the types that `modulator.types` has, in a row of buttons of their own, and a click on one adds a modulator of it with
`modulator.add` (p. 1070); a click on the slot again closes the list. The rows are built again only when what they show
changes, so a change elsewhere in the project keeps a button, with the focus that a click gave it, and when the section
they stand in is another element, which is empty again: the inspector shows every track in one body, so its rows are
built for the track it shows now, while a mixer that builds its strips again gets new sections and builds its slots in
them again. A MIDI track's channel takes no modulators, so its section is unavailable.

**The mixer's Modulators section** (pp. 447, 475-476, 1068) shows the same slots in every strip, from the same
`ui::ModulatorSlots`: Set up Sections adds it to a strip (p. 477), and a click on a free slot lists the types in it, a
click on a modulator's name opens its control panel, and a click on its Bypass button switches it off and on, as in the
inspector. A used slot shows both, the modulator's name and its Bypass button: the name takes what the row leaves on one
line, which a long one ends in an ellipsis whose tooltip shows all of it, and the button stands beside it, so that the
row takes no second line. A free slot's Add Modulator button takes the row the same way. The types that a free slot
lists stand one below the other, since a strip is 68 dp wide and a button needs 64 of them at least, so that each type
lies within the strip; with the list open the section gives way to the sections around it and to the fader, and scrolls
inside, as the Sends section does. The rows it builds carry the mixer's classes (`mixer-row mixer-modulator` and the
classes within them) and the list its own (`mixer-modulator-types`), so that a strip's look follows its style sheet. A
bus, an input or output channel and a MIDI channel have no modulators, so their strips keep the section empty. The
Channel tab is to show the slots too (p. 188).

**Modulation connections on control panels** (pp. 1073-1074, `ui::ModulationConnections`): the panels of insert effects,
instruments and modulators have Modulation Connections, which is lit while modulators move one of the panel's
parameters. It shows them with their modulator, whose control panel it opens, their parameter, whose name opens the
list of destinations as the tab's does (p. 1073), with Learn Parameter and the track's parameters that
`modulator.connect` takes, depth, polarity, bypass and removal; Bypass All and Remove All for the panel's connections,
each one undo step; Show Modulators, which opens the Modulators tab and selects the panel's track, unless another track
is pinned there; and a new connection from a modulator of the track, or a new one, to a parameter of the panel that is
chosen or learned.

## Not yet

- The scripted modulator (pp. 1063-1064), which has its own ticket,
  [GNUbase/GNUbase#3421](https://github.com/GNUbase/GNUbase/issues/3421) and waits for the decision how Lua stays off
  the audio thread.

- Automation of the modulators' own parameters.

- What the modulation adds at a connection's value while it plays (p. 1067): a connection shows the range its depth
  and polarity can move the value over, which needs nothing of the signal, and not the amount it adds at this moment,
  which needs what a modulator plays while it plays — the waveform display has what it plays over a cycle, not a
  chosen time frame.

- The time frame that a click in a waveform display chooses for all of them (pp. 1054-1056): a waveform display still
  shows one cycle of its modulator's speed, four for Random.

- The modulator slots of the Channel tab (p. 188): the inspector's Modulators section and the mixer's strips have them,
  the Channel tab doesn't yet.

- A strip's Modulators section has no Bypass row of its own (pp. 447, 475-476): a button above its slots that bypasses
  all of the channel's modulators at once, and the mixer toolbar's state button that bypasses the modulators of all
  visible channels, as the toolbar's Deactivate All buttons do for the other states. The tab's Bypass All Modulators of
  Track (`modulators.bypassAll`, p. 1068) is the only one so far, and each slot's Bypass button is the strip's.
  How the section shows its slots is decided: each used one shows the modulator's name and its Bypass button, and each
  free one adds a modulator of a type that it lists.

- Notes played live don't retrigger a modulator; the notes of the parts do.

## Checks

`tests/modulators_tests.cpp`: the wave of every type and its parameters step by step, the `waveform` that
`modulator.list` gives for each of them, the sample and hold waveforms
holding a random value per cycle, the same in every render, the envelope follower's attack, release, threshold, gain and
side-chain input, what it hears of its own track (a clip, an instrument, not an input the track doesn't monitor), the
side-chained sample & hold, the project sync from any position, hold, retrigger and notes, also around a cycle jump,
modulators of modulators, depth, polarity and ranges around an automated value, plugins that interpolate; renders of a
modulated fader, which match for 1, 2 and 8 processing threads, send, drum pad, plugin parameter and pan, and behind
latency; trigger tracks that are frozen, soloed out and muted, and freezes; every command with undo and redo, the A/B
settings' switches, apply, saving and loading; and the range a connection says its depth and polarity move a
destination over, in fixed decibels for the fader, a send and the pre gain, where the gain is what moves, and in the
destination's own values for the pan and another modulator's parameter; saving, loading, duplicating and importing; and
track presets carrying
the modulators with their connections, trigger tracks and side-chain sources remapped, and leaving out a side-chain
source that would close a routing loop. `tests/pluginstates_tests.cpp` saves and loads a hosted plugin while a modulator
moves it, and loads presets, turns its knob, switches its A/B settings and crashes its host meanwhile;
`tests/pluginslots_tests.cpp` checks `settingsSerial`. `tests/rtcheck_tests.cpp` adds, connects and removes modulators
of every type, with side-chain sources, while they play. A bypassed modulator's side-chain source still counts in the
routing loop check, in `tests/modulators_tests.cpp` too. The side-chain and preset commands, the project sync of both,
and a render of an envelope follower side-chained from another track are in `tests/modulators_tests.cpp` too;
`tests/modulatorspanel_ui_tests.cpp` drives the Modulators tab and its A/B controls, drags a modulator to another slot
with its connections and out of the panel, which removes it, and steps a control panel through its type's presets and
loads one from its browser, whose event received indicator it lights from the MIDI activity of its own instrument
track's channel and of the MIDI track that triggers it and lets go out, the waveform display that sets a Step
Modulator's levels, one undo step a press and its drag, and resets them, draws a ramp and moves all of them, the ramps
that Slope and Slope Amount give the steps, and adds and deletes a Shaper's nodes, bends a falling segment upwards,
straightens a segment and drags a node onto its neighbour, Reverse, Shift Left and Shift Right, Snap to Grid on both
editors and a symmetric ramp, a Shaper's Grid Resolution, and its curve types, and learn mode on the channel strip's
sections, `tests/modulatorslots_ui_tests.cpp` a mixer strip's Modulators section, which lists the track's slots, adds a
modulator of a type in a free one, opens the control panel from its name and switches it off with its Bypass button,
which leaves a MIDI channel's strip without slots, and audits the rows' texts in pseudo mode, and
`tests/modulation_ui_tests.cpp` the parameters' context menus, the modulators' control panels and the connections on
control panels, including choosing another destination from the list or by learning it, and a list that follows inserts
added or removed while it is open. `tests/pluginpresets_tests.cpp` checks that presets, copied
settings and FX chain presets of hosted and built-in effects and hosted instruments keep a moved parameter's own value,
also while the audio device runs in simulated real time with a macro or a flat lane, and that a lane step during a save
gives the plugin the stepped value afterwards; `tests/pluginparameters_tests.cpp` checks that a hosted plugin's values
rescan changes a modulated parameter's own value only when the plugin changed it, and that an LFO moving a parameter
through several rescans leaves the document's own value alone, also with a block held between noting the LFO's next
value and giving it to the plugin, as does an automation lane.
