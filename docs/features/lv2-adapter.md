# LV2 adapter

The LV2 adapter (`src/pluginhost/lv2`, #149) runs LV2 plugins in the plugin host process on Linux and maps them onto the
plugin API ([plugin-api.md](../plugin-api.md)). It finds, reads and loads them with
[lilv](https://github.com/lv2/lilv), which is linked in with the libraries it needs
([dependencies.md](../dependencies.md)). Windows and macOS builds don't have it.

A plugin file is a `.lv2` bundle, a folder. The scan searches `/usr/lib/lv2`, `/usr/lib64/lv2`, `/usr/lib32/lv2`,
`/usr/local/lib/lv2`, `~/.lv2` and the folders in `LV2_PATH` ([plugin-manager.md](plugin-manager.md)). A plugin's id is
`lv2:` and its URI. A bundle's plugins that require a feature the adapter doesn't have are left out of the list, with a
warning in the host's log; the bundle's other plugins run. That goes above all for plugins that need blocks of a fixed
or a power-of-two length, which GNUbase's blocks aren't.

## Mapping

| LV2 | GNUbase |
|---|---|
| `lv2:AudioPort`, one per channel | the ports of a port group are one audio port. Without groups, the first two main ones are one, and so are the first two with `lv2:isSideChain`; each further one is a port of its own |
| `lv2:ControlPort`, input | a parameter; its id is the FNV-1a hash of the port's symbol, its module the port group's name |
| `lv2:ControlPort`, output | a read-only parameter, whose changes are output events that aren't recorded |
| `patch:writable` property with a number or boolean range | a parameter; its id is the FNV-1a hash of the property's URI, with its label, range, default and unit as a port's |
| `patch:readable` property that isn't writable | a read-only parameter |
| `atom:Path` property | a file parameter (`ParamInfo::File`): the value is the FNV-1a hash of the path, the text is the path |
| `lv2:toggled`, `lv2:integer`, `lv2:enumeration`, scale points | steps and their texts |
| `lv2:sampleRate` ranges | the range at 48 kHz, at every sample rate, so automation keeps its values |
| `pprops:notAutomatic`, `pprops:notOnGUI` | not automatable, hidden |
| `lv2:enabled` | the bypass parameter, which is its opposite |
| `lv2:freeWheeling` | set for offline blocks |
| latency output port | `Latency`. It is read in a silent block before the plugin is activated; a later change restarts the plugin |
| `atom:AtomPort` with MIDI | a note port that takes and gives MIDI 1.0; notes become MIDI with the converter that every format shares |
| `atom:AtomPort` with `time:Position` | the transport, sent when it isn't what follows from the last one |
| `lv2:isLive` | `Render`: the plugin needs real time |
| worker | a thread per plugin instance. Offline and while a state is restored, the work runs at once, so that a render doesn't depend on the thread |
| state | the Turtle lilv writes, with the control ports' values and what the plugin's state interface stores. `state:loadDefaultState` is honored |
| `pset:Preset` | `Presets`, from the plugin's bundle and every installed one |
| `log:log` | GNUbase's log |

- **Sub-blocks.** A control port has one value per `run()`, so a block is split where a parameter changes, but no part is
  shorter than 32 frames (`plugin::g_minParameterSubBlock`): a change that comes sooner waits that long.
- **patch: properties** (#3082). A plugin lists its properties with `patch:writable` and `patch:readable`, and describes
  them in its Turtle as an `lv2:Parameter`: `rdfs:label`, `rdfs:range`, `lv2:minimum`, `lv2:maximum`, `lv2:default` and
  `units:unit`. A number the plugin gives no range for has its type's range, an integer's own and a wide one
  otherwise, rather than 0 to 1, and an integer's value is rounded, not cut off. They go through the atom port that
  supports `patch:Message`, the one designated `lv2:control` when there is one, whose sequence carries the MIDI and
  the transport too. A sequence is in the order of its frames: the `patch:Get`s of the first block after the plugin is
  activated or a state is restored and the `patch:Set`s that waited for a block come first, at frame 0, and each
  change goes at its own frame, after the transport's changes that come earlier, so the block isn't split as for a
  control port. What the plugin sends as `patch:Set` comes back as output `ParamValue` events that aren't recorded, so
  the engine's mirror follows the plugin's own changes too. A property whose range is `atom:Path` is a file: its
  parameter's value is the FNV-1a hash of the path and its text is the path
  (`ParamInfo::File`, [plugin-api.md](../plugin-api.md)), so a file is set through the engine API's text, as
  `parameter.set`'s `text`, and so through MCP and Lua. Every path stays known while the plugin lives, in a list the
  main thread grows — what the plugin itself sends goes through a small intake that the main thread moves into the
  list — so a hash always has its text again; a value that is no path's hash is sent to the plugin as nothing. The
  generic panel has no control for a file yet, so it doesn't list file parameters (`parameter.list`'s `file`). The
  state holds the properties: they are properties of the plugin's state, which its state interface saves and
  restores, as LV2 plans them, and a change that waits for a block is given to the plugin with a `run()` of 0 frames
  before the state is saved, its worker's work run at once for that one run, and doesn't go over a state that was
  just restored.
- **Sample rate.** An LV2 plugin is made for one sample rate and a longest block. Activating it at another rate or with
  longer blocks makes a new instance, which gets the old one's state; an open editor closes.
- **Restoring a state** must not come at the same time as `run()`. Meanwhile the audio thread doesn't wait but gives
  silence, and the main thread waits for the end of the running block. The parameter changes of such a block come into
  effect on top of the state in the next block that runs, and if it had notes or MIDI, every note ends there, as in a
  reset. What the plugin's worker answers reaches it before the restore ends, so the state can be saved right after.
  Saving a state needs none of this.
- **Activating and deactivating** wait for the worker, since LV2 allows no other call for the instance meanwhile.
- **Reset.** LV2 has none that an audio thread may call. The adapter sends all sound off and all notes off to every MIDI
  input; an effect's delay lines keep what they hold.
- **Libraries** stay loaded until the host process ends. Some can't be loaded a second time, among them Calf's, whose
  SoundFont player registers types with GLib.

Not mapped: `patch:` properties of another range than a number, a boolean or a path, old event ports, CV ports,
which get silence, and MIDI 2.0 and MPE.

## Editors

`Lv2Ui` maps an X11 editor (`ui:X11UI`) to the `Gui` extension. LV2 makes an editor inside its parent window, so it
exists from `guiSetParent` on. It gets `ui:parent`, `ui:resize`, `ui:portMap`, `ui:touch`, `ui:idleInterface`, the
options for the scale, the sample rate and the update rate, and, since it runs next to its plugin, `instance-access` and
`data-access`. A host timer calls its idle function 30 times a second and tells it the control ports' values that changed
and the atoms the plugin sent. What it writes to a control port reaches the audio thread through a queue and the engine
as an output event, with gestures from `ui:touch`; atoms go to the plugin's input port. Editors for other toolkits (Gtk,
Qt) are not shown.

The host process has no windows of its own on Linux yet (#69), so, as for a VST3 plugin there, `plugin.openEditor`
reports that the editor can't be shown until it has.

## Tests

`tests/lv2_adapter_tests.cpp` runs the bundle in `tests/lv2adapter` in process and through a plugin host process: the
list of plugins, ports and parameters, sub-blocks, side-chain, bypass, MIDI and transport, the audio thread under the RT
checker, the worker in real time and offline, state at another sample rate, blocks that come during a restore, presets,
latency, an editor that opens no window, and the `patch:` properties in both directions: set at their frames without
splitting the block, the plugin's own changes and its answers to `patch:Get`, a file set through its path, the state
that holds them, and all of it through a host process. "an LV2 plugin's atom sequence is in the order of its
frames, and its files stay known" checks the frames of a block with a note, a loop jump and a change behind them right
after the activation, a change that waits for a block not going over a restored state, the waiting value in a state
saved before any block runs — the file it loads in its worker, so that work runs at once for the `run()` of 0 frames
— every path staying known, the paths the plugin itself reports, more than the intake's four slots, and a value that
is no path's hash sent as nothing. "the installed LV2 plugins
load, process, keep their state and load their presets" does so with every bundle in the folder that
`GNUBASE_TEST_LV2_FOLDER` names, each in a host process, and is skipped without it. CI's `linux-x64-gcc` job installs
the x42 and Calf plugins and sets it to `/usr/lib/lv2`.
