# Audio Unit adapter

The Audio Unit adapter (`src/pluginhost/au`, #148) runs version 2 Audio Units in the plugin host process on macOS and
maps them onto the plugin API ([plugin-api.md](../plugin-api.md)), as the format `au`. It uses the system's frameworks
only, so it adds no dependency. Version 3 units, which are app extensions, are not hosted yet.

A plugin file is a `.component` bundle. The scan searches `/Library/Audio/Plug-Ins/Components`,
`~/Library/Audio/Plug-Ins/Components` and `/System/Library/Components`, which has the system's own units
([plugin-manager.md](plugin-manager.md)). The bundle's `Info.plist` lists its units. The adapter takes effects
(`aufx`), music effects (`aumf`), instruments (`aumu`), generators (`augn`, as instruments) and MIDI processors
(`aumi`, as note effects). It leaves out mixers, converters, output devices, panners and offline effects, the system's
generators, which play what only a program can give them, and units without a factory function, with a warning in the
log.

A plugin's id is `au:` and its type, subtype and manufacturer: `au:aufx/dely/appl`. The adapter loads the bundle's
library itself and registers its factory function for the host process only (`AudioComponentRegister`). So the unit is
the one of the scanned file, whatever else is installed with the same codes, and a component needn't be installed.
Units without an arm64 library run in the x86_64 bridge on Apple Silicon ([plugin-bridges.md](plugin-bridges.md)).

## Mapping

| Audio Unit | GNUbase |
|---|---|
| input and output elements | audio ports: element 0 is the main one, further inputs are side-chains, further outputs auxiliary. The main ports are stereo if the unit supports that, the others have the unit's channel count. A MIDI processor shows none |
| `SupportedNumChannels`, `SupportedChannelLayoutTags`, `AudioChannelLayout` | `ConfigurableAudioPorts`: mono, stereo and surround ports, see below |
| global parameters | parameters with the unit's own ids, names, clumps (as the module) and units |
| `Boolean`, `Indexed`, value strings | steps and their texts; other texts come from the unit if it makes them |
| not writable, `NonRealTime` | read only, not automatable |
| `BypassEffect` | a parameter Bypass after the others, with the bypass flag, see below |
| parameter events and gestures of an event listener | output events of the next block or flush |
| `MusicDeviceMIDIEvent`, `MusicDeviceSysEx` | a note port that takes MIDI 1.0; notes become MIDI with the converter that every format shares |
| `SupportsMPE` | the note port prefers MPE: each note on a member channel of the lower zone, with its expressions |
| MIDI output callback | a note port that gives MIDI 1.0 |
| host callbacks | the transport at the start of the sub-block |
| `ClassInfo` | the state, as the XML property list that an `.aupreset` file has. A state of another unit is refused |
| factory presets, `.aupreset` files | `Presets`, see below |
| `ContextName` | the name of the track or bus (`HostTrackInfo`), again when it changes |
| `Latency` | `Latency`, read when the unit is activated; another value restarts the plugin |
| `TailTime` | `Tail`; endless for a unit that doesn't say |
| `ParameterList` changes | the parameters are read again while the unit is inactive, so other ids ask for a restart |
| `OfflineRender` | set for offline blocks |

- **Sub-blocks.** A block is split where a parameter changes, but no part is shorter than 32 frames
  (`plugin::g_minParameterSubBlock`), and where a transport segment starts, since a unit asks for the transport once
  per render call.
- **Inputs are copied** for the unit, which may write into what its render callback gives it.
- **Units post changes that are none**, often from `Initialize`. Restarting them for each would initialize them again and
  again, so the adapter compares the latency and the parameter ids with those it read.
- **Changes from the unit** arrive on the main run loop, which the host process runs 50 times a second, also while the
  user drags a control in the unit's view.
- **The bypass** is a property and no parameter of the unit, so its parameter has an id of the adapter's own
  (`0x62797073`). Setting a property may allocate or lock, so while the unit plays, the main thread sets it soon after
  the parameter's event, and the parameter isn't automatable. An offline render sets it at the event. A unit's state
  doesn't say whether it is bypassed: the adapter adds an entry `gnubase-bypass` to it, except to a preset's. The
  slot's own Bypass button is the engine's for every format, with the plugin's latency kept.
- **Surround ports.** The plugin API has a port's channels in the order of `WAVE_FORMAT_EXTENSIBLE`'s speaker bits, a
  unit in the order of its layout tag. The adapter takes the first of the unit's tags that has the same speakers and
  reorders the channels (`aulayout.h`); where a layout has Rear Surround speakers too, its Left and Right Surround are
  the side speakers. A unit that takes layouts described channel by channel gets them in the port's order, and one that
  names no layouts gets the channels as they are. A request is applied as a whole or not at all, while the unit is
  inactive.
- **Preset files** are those in `~/Library/Audio/Presets/<vendor>/<name>` and, as factory presets,
  `/Library/Audio/Presets/<vendor>/<name>`, by the component's name `<vendor>: <name>`. Their subfolders are the
  categories. Another unit's file is refused when it is loaded.
- **A unit that fails to render** gives silence, and the log says so once per activation.

## Editors

`AuEditor` shows a unit's own Cocoa view (`kAudioUnitProperty_CocoaUI`) as an embedded editor, in a frame window of the
host process ([plugin-editor-windows.md](plugin-editor-windows.md)). The view can be resized if its autoresizing mask
says so, and a size that it takes itself resizes the frame. Parameter changes by GNUbase are announced to it as AUv2
views expect it (`AUEventListenerNotify`), from the main thread. A unit without a view has no editor: the rack's control
panel shows its parameters.

## Not yet

These stay in #148: version 3 units, with their user presets, and tests with free third-party units. Ambisonic ports
aren't mapped either.

## Tests

`tests/au_adapter_tests.mm` runs test plugins that are also built as Audio Units
([tests/plugins](../../tests/plugins/README.md)), from the build folder: the list of units, parameters and their texts,
sub-blocks, side-chain, notes, MIDI output, MPE, tail, latency, a changed parameter list, the bypass in real time and
offline, state, presets and preset files in a home folder of the test's own, mono, 5.1 and 7.1 ports with the unit's
channel order, the track's name, the transport and the view with edits in both directions, with the audio thread under
the RT checker; then a scan and an editor in its frame through a plugin host process. "the system's own Audio Units are
found by a scan, process and keep their state" does that with every unit of the system's `CoreAudio.component`. The bridges' tests run the Audio Units in the x86_64 host too.
`.github/workflows/macos-plugins.yml` runs all of them (tags `[au]` and `[bridge]`) on Apple Silicon once a week and for
pull requests that change the adapter, the frames or the bridges. It builds only their two test files
(`GNUBASE_TEST_FILES` in `tests/CMakeLists.txt`): a new file with these tags has to be added there.
