# Modulators

A modulator (#187, reference manual pp. 1049–1077) makes a signal, such as an LFO's, that moves parameters of its track:
the fader, the pan, a send's level, the channel strip, a plugin's or the instrument's parameters, or the parameters of
another modulator of the track. A track with an audio channel has up to 8 (p. 1070).

## Commands

| Command | What it does |
|---|---|
| `modulator.types` | The types with their parameters: key, name, range, default, unit and the names of a choice's values |
| `modulator.list` | A track's modulators, or all, with their settings and connections |
| `modulator.add` | A new modulator of a type on a `track`, or a `copy` of one without its connections (Duplicate) |
| `modulator.set` | Its name, bypass, place, parameters, a shaper's nodes and the track whose notes trigger it |
| `modulator.remove` | Removes one, or all of a track |
| `modulator.connect` | Connects it to a parameter (`target`), with `depth`, `bipolar` and `bypass` |
| `modulator.setConnection`, `modulator.disconnect` | Change and remove a connection |

Each change is one undo step and emits `modulators.changed` with the whole list, as undo and redo do. `project.get` and
GNUbase's entry of the project file have the list as `modulators`; files from before it have none. The modulators are
copied with their track (`track.duplicate`, `track.export`, `track.import`, `track.savePreset` with
`track.addFromPreset`), connected to the copies' plugins; a duplicate keeps a trigger track that wasn't duplicated with
it. A plugin that goes takes the connections to its parameters along, and a track, or a folder's group channel, its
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
The volume's and the pre gain's range is that of the linear gain. The modulators run in their order; a connection to an
earlier one takes effect a step later, so loops between them are harmless. Random values come from the modulator's id
and its cycle, and nothing depends on another thread, so renders are bit-identical for any number of processing threads.

The player keeps the signals of the last steps. Where a parameter's audio arrives late, behind a plugin with latency or
on a channel fed through one, the parameter gets the signal from that many frames ago (`AutomationDelays`), so that it
moves the same audio as without the latency.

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
parameter keeps its own value if the value read is the one the slot last gave it and that stayed the same across the
read: the audio thread updates the last given value in every block, so a block that runs while the rescan reads makes
the read value differ without a plugin change. A read value that differs from both is the plugin's own change, such as
a preset it loaded and told only by asking for a rescan, and becomes its own. Presets saved with `plugin.savePreset`,
copied settings (`plugin.copySettings`) and FX chain presets (`channel.saveFxChainPreset`) hold the own values of
parameters that automation or modulation moves: while the plugin saves, a block sends those values to it at its start
(or a flush hands them over when no block runs, excluding a block meanwhile), withholds the signal's values for them
and gives the last one it withheld, or the value from before, back afterwards, for built-in and hosted effects and
hosted instruments alike. The A/B bank that `plugin.compare` leaves, and the one `plugin.applyCompare` fills, get the
own values of modulated and automated parameters beside the live state, as a saved project does.

As in the reference (p. 1049), modulation isn't written as automation.

## Not yet

- The Envelope Follower and the side-chain inputs, and the scripted modulator, which needs Lua kept off the audio thread.
- Modulators in the user interface: the Modulators tab and window, the control panels and Assign to Modulator.
- Modulator presets and A/B settings, and automation of the modulators' own parameters.
- Notes played live don't retrigger a modulator; the notes of the parts do.
- `track.loadPreset` leaves a track's modulators as they are.

## Checks

`tests/modulators_tests.cpp`: the wave of every type and its parameters step by step, the project sync from any position,
hold, retrigger and notes, also around a cycle jump, modulators of modulators, depth, polarity and ranges around an
automated value, plugins that interpolate; renders of a modulated fader, which match for 1, 2 and 8 processing threads,
send, drum pad, plugin parameter and pan, and behind latency; trigger tracks that are frozen, soloed out and muted, and
freezes; every command with undo and redo; saving, loading, duplicating and importing. `tests/pluginstates_tests.cpp`
saves and loads a hosted plugin while a modulator moves it, and loads presets, turns its knob, switches its A/B settings
and crashes its host meanwhile; `tests/pluginslots_tests.cpp` checks `settingsSerial`. `tests/rtcheck_tests.cpp` adds,
connects and removes modulators while they play. `tests/pluginpresets_tests.cpp` checks that presets, copied settings
and FX chain presets of hosted and built-in effects and hosted instruments keep a moved parameter's own value, also
while the audio device runs in simulated real time with a macro or a flat lane, and that a lane step during a save
gives the plugin the stepped value afterwards; `tests/pluginparameters_tests.cpp` checks that a hosted plugin's values
rescan changes a modulated parameter's own value only when the plugin changed it, and that an LFO moving a parameter
through several rescans leaves the document's own value alone.
