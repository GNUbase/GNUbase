# Test plugins

GNUbase's own minimal plugins for testing plugin hosting (#63). They are small, deterministic and free of any GUI, so tests can check exact output, and two of them misbehave on purpose to test that a crashing or hanging plugin never takes GNUbase down (CLAUDE.md, rule 3).

| Plugin | Id | What it does | Parameters |
|---|---|---|---|
| analyzer | `org.gnubase.test.analyzer` | Analyzer: passes its stereo input through unchanged; its CLAP features are only `analyzer`. | none |
| gain | `org.gnubase.test.gain` | Multiplies its stereo input by a gain, from the event's sample offset on, without smoothing. | Gain (-60 to +12 dB) |
| synth | `org.gnubase.test.synth` | Instrument: 16 sine voices with a 2 ms attack and a linear release of up to 2 s, its tail. Sends a note end event when a voice has faded out or was taken for a new note because all 16 were busy (CLAP only). Plays CLAP notes, MIDI note on/off and VST3 note events. | Volume (dB), Release (ms) |
| latency | `org.gnubase.test.latency` | Reports a latency and delays its input by exactly that many samples. Changing the latency while active asks the host for a restart; the new latency applies on the next activate. Has a low-latency mode, which delays by a quarter of the parameter (CLAP only, `org.gnubase.low-latency/1`). | Latency (0 to 48000 samples, default 64) |
| paramstress | `org.gnubase.test.paramstress` | 1024 parameters with ids that are not contiguous: continuous, integer, list and switch parameters. While "Emit automation" is on, each block changes eight parameters itself, each with gesture begin, value and gesture end, like a user turning knobs in an editor. Audio passes through. | Emit automation, Parameter 1 to 1023 |
| crash | `org.gnubase.test.crash` | Crashes with an access violation as soon as Crash is set to On, on whichever thread sets it, or when it loads a state saved with Crash on load On (see below). | Crash, Crash on load (Off, On) |
| hang | `org.gnubase.test.hang` | Stops responding forever as soon as Hang is set to On, on whichever thread sets it, or when it loads a state saved with Hang on load On. | Hang, Hang on load (Off, On) |
| stateblob | `org.gnubase.test.stateblob` | Saves "Size" bytes of pseudo-random data generated from "Seed", with a header and a checksum, and refuses to load a state whose length or checksum is wrong. | Seed, Size (0 to 16 MiB, default 64 KiB) |
| sidechain | `org.gnubase.test.sidechain` | Adds its side-chain input to its main input; the CLAP and test format wrappers give it a side-chain input port. | none |
| sidechaininstrument | `org.gnubase.test.sidechaininstrument` | Instrument that outputs its side-chain input, optionally gated by notes. The CLAP and test format wrappers give it one side-chain input port. | `Gate with notes` |
| ara | `org.gnubase.test.ara` | Only as CLAP and VST3: edits an audio file through ARA 2: a gain, which the Gain parameter sets on the main thread and which is halved each time the editor is shown (CLAP only). Reads the project's musical context (tempo, bars, key signatures, chords and tuning) and records what it read in its archive; when the context changes, it marks its state dirty, and if its editor started playback, stops it and turns the cycle off. With chords in the musical context, its editor starts playback in a cycle from 1.5 s with the range 1 s to 3 s. The Playback parameter (0 none, 1 start, 2 stop, 3 set the position to 1.5 s, 4 set the cycle range to 1 s + 2 s, 5 enable the cycle, 6 disable it) asks the host for the same transport control. Plays the edited file at the project position; silent without ARA. Reads the file with a margin before its start and after its end, and is silent if the host calls that an error or the margin isn't silent. An instance for editing plays previews instead: while the transport is stopped, the gain it set last, and while it plays, an eighth where the first file's region is, two eighths for the second and so on. Of several files it edits the first two when its editor is shown. | Gain (0 to 2, default 1), Playback (0 to 6, default 0) |
| editor | `org.gnubase.test.editor` | Only in the test format: asks its host through `HostGui` to resize, show, hide or close its editor. | Request (resize, show, hide, closed), Width, Height, Destroyed |
| latencyinstrument | `org.gnubase.test.latencyinstrument` | Only in the test format: instrument: plays a steady tone while a note is held, delayed by its reported latency. | Latency (0 to 48000 samples, default 128) |
| plaininstrument | `org.gnubase.test.plaininstrument` | Only in the test format: instrument: plays the same steady tone while a note is held, with no latency. | Latency (0 to 48000 samples, default 0) |
| slownote | `org.gnubase.test.slownote` | Only in the test format: instrument: plays a steady tone while a note is held, takes 300 ms for one at full velocity, and keeps its voices when it is reset or activated again. | none |
| mainloop | `org.gnubase.test.mainloop` | Only in the test format: posts work to its main thread when it is made, as a window message on Windows and a run loop block on macOS, and sets its parameter once that ran. | Ran (0 or 1) |
| patch, patchsynth | `org.gnubase.test.patch`, `org.gnubase.test.patchsynth` | Only in the test format: an effect and an instrument that choose another patch each time their editor is shown, which changes their state but no parameter that they report. The instrument names one key after the patch chosen last. | Level (0 to 1, default 0.5) |
| multioutput | `org.gnubase.test.multioutput` | Only in the test format: instrument: latencyinstrument with two further outputs, Bass (stereo, at a half) and Click (mono, at minus a quarter), which are silent until the host activates them. | Latency (0 to 48000 samples, default 128) |
| multioutputallmain, multioutputnomain, multioutputsecondmain | `org.gnubase.test.` and the name | Only in the test format: instruments: multioutput with every output, none or the second flagged as a main one; a flagged output is active from the start. | Latency (0 to 48000 samples, default 128) |
| notutf8 | `org.gnubase.test.notutf8` | Only in the test format: instrument, silent: its name, vendor and every other text it reports have a Latin-1 byte, which is not valid UTF-8. | Höhe, in Latin-1 (0 to 1, default 0) |
| gateinstrument | `org.gnubase.test.gateinstrument` | Only in the test format: instrument: outputs its side-chain input while a note is held. | none |

Every plugin has a stereo output port; all but the synth and the test format's tone instruments have a stereo input port. Every plugin has parameters and state; the state of all but stateblob is the list of parameter values. Gain also has three factory presets (Unity, Loud and Quiet), which the CLAP wrapper offers through a preset discovery provider and preset-load, and the test format offers through `plugin::Presets`.

## Crash and hang on demand

The crash and hang plugins misbehave on the thread that sets Crash or Hang:

- a parameter event in a processed block: the audio thread,
- a parameter flush while the plugin is inactive: the main thread.

Setting Crash on load or Hang on load does nothing by itself, so a host can save a state with it On. Loading that state crashes or hangs the plugin on the main thread, while it loads. So a project saved with it On crashes or hangs its plugin host again when it loads, which is what tests of reloading after a crash need. Never trigger them in the test process itself: only in a plugin host process (#64, #65). Tests that go through every plugin use a list without crash and hang, so a test that sets parameters can't trigger them by accident.

## Layout

- `common/testplugin.h`, `common/testplugin.cpp`: the format-independent plugin interface (parameters, events, process, state, latency) and its defaults.
- `common/<name>.cpp`: one file per plugin, each defining `pluginDescriptor()` and `createPlugin()`.
- `clap/wrapper.cpp`: turns a test plugin into a CLAP plugin: `clap_entry`, a factory with one plugin, a preset
  discovery provider for its factory presets, and the audio-ports, configurable-audio-ports, audio-ports-activation,
  note-ports, note-name (instruments only), remote-controls, context-menu, params, state, preset-load, latency, tail,
  render, voice-info (16 of 32 voices), gui and, for the latency plugin, GNUbase's low-latency extensions (the synth's
  longest release, 0 for the others; none of them requires hard real time; the side-chain test plugins get a side-chain
  input port; the layouts are mono or stereo; the fake editor reports sizes, resizing and host requests such as resize and close without an OS window).
- `vst3/wrapper.cpp`: turns a test plugin into a VST3 plugin: the module entry points and `GetPluginFactory`, a factory with one class, and a single component that is processor and edit controller at once (see below).
- `fst/wrapper.cpp`: turns a test plugin into an FST plugin: `VSTPluginMain` and the dispatcher with parameters (0 to 1, mapped linearly onto each range), the presets as programs, notes from MIDI, automation output and the state as a chunk. Only gain, synth, paramstress and stateblob are built as FST plugins (`GNUBASE_FST_TEST_PLUGINS`).
- `common/Info.plist.in`: the Info.plist of the macOS bundles of all formats.
- `au/wrapper.mm`, `au/Info.plist.in`: turn a test plugin into a version 2 Audio Unit on macOS, with a Cocoa view that
  edits the first parameter when it is clicked. Its initialization posts changes of the latency, the parameters and the
  tail that didn't happen, and an instrument sends the MIDI it gets to its MIDI output. Effects have the bypass
  property, gain also takes mono, 5.1 and 7.1, and the synth's component has a second unit that takes MPE. Built for gain, latency,
  paramstress, sidechain, stateblob and synth, into `<build>/plugins/<config>/au/gnubase-test-<name>.component`.

Each plugin is built from its own file plus the shared code into a plugin of its own per format, so a test can load, scan or blocklist one without the others. Another format only needs another wrapper; the plugins themselves stay the same.

## VST3

The VST3 wrapper uses only the interface headers of the VST3 SDK (`ext/vst3sdk/pluginterfaces`) and implements the interfaces itself. It refers to the SDK's namespace through the `vst` alias from `src/pluginhost/vst3/vst3ns.h` ([docs/dependencies.md](../../docs/dependencies.md#vst3-sdk)). What differs from CLAP:

- **One object.** Each plugin's component (`IComponent`, `IAudioProcessor`) is also its edit controller (`IEditController`): `getControllerClassId` returns `kNotImplemented`, and hosts query the controller from the component. The class isn't distributable (`classFlags` 0). The factory implements `IPluginFactory3`; the class id is hashed from the plugin's id, so it is stable across builds.
- **Normalized parameters.** Hosts see values from 0 to 1, mapped linearly onto each parameter's range. Stepped parameters have `stepCount` set and follow VST3's rule for discrete values: of n steps, step k is k/n, and a normalized value v is step min(n, floor(v·(n+1))). Parameters with value names are lists. Parameter changes from the host's queues are linear segments as VST3 defines them: the first point sets the value, and each later point ramps linearly from the previous point's offset to its own; the points of all queues and the note events are sorted by time, those at the same time in the order the host sent them.
- **Who sets values.** While the plugin is active, the processor owns the values: `setParamNormalized` on the controller doesn't change them then, because the host sends the same change to the processor. While inactive, `setParamNormalized` sets the value on the main thread, like CLAP's parameter flush, so it is the main-thread trigger of crash and hang.
- **Restart.** The latency plugin asks for a restart on the audio thread. VST3 only allows `restartComponent` on the main thread, so the wrapper passes it on with `kLatencyChanged` the next time the host calls `setParamNormalized`, which hosts do for every change they send to the processor. `setState` calls `restartComponent` with `kParamValuesChanged`, plus `kLatencyChanged` when the loaded state changed the latency of an active plugin.
- **Reset.** `setActive(true)` and `setProcessing(false)` reset the plugin's state, like CLAP's `reset`: no synth voice survives a restart, e.g. for a new latency or sample rate.
- **Tail.** `getTailSamples` reports the plugin's longest tail at the sample rate from `setupProcessing`: the synth's longest release, `kNoTail` for the others.
- **Output events.** Parameter values the plugin sets itself go to the output parameter changes. Gestures and note end events have no VST3 equivalent in process, so the parameter stress plugin's automation comes without gestures and the synth's voices end silently.
- **State.** `getState` and `setState` of the component and of the controller have the same signatures, so one implementation serves both; `setComponentState` has nothing left to do. `setState` reads until the stream returns no bytes or reports a short read as `kResultFalse`, as a file stream does on its last read, and keeps the bytes of that read.
- At most 8192 input events per block are used (the buffer is allocated on activation, not in process). Only 32-bit samples and stereo buses are supported.

## Building

The CMake option `GNUBASE_TEST_PLUGINS` (on by default, so on in CI's other jobs) builds them, with the CLAP SDK in `ext/clap`, the VST3 SDK in `ext/vst3sdk` and the FST header in `ext/fst`, which the plugin host needs too. Tests that use the plugins are guarded with `#ifndef GNUBASE_NO_TEST_PLUGINS` (the tests target defines it with the option off), as are the helpers only they use. The CI job `no-test-plugins` builds `gnubase-tests` with the option off on every pull request (Clang, Debug, no tests run), and ui-macos.yml does on main, so an unguarded use fails on the pull request instead of in main's macOS run. The target `gnubase-test-plugins` builds them all, and `gnubase-tests` depends on it. They go into `<build>/plugins/<config>/clap/`, `<build>/plugins/<config>/vst3/` and `<build>/plugins/<config>/fst/`, with each platform's layout; an FST plugin is `gnubase-test-gain.dll` on Windows, `gnubase-test-gain.so` on Linux and the bundle `gnubase-test-gain.vst` on macOS:

| Platform | CLAP | VST3 |
|---|---|---|
| Windows | `gnubase-test-gain.clap`, a DLL | `gnubase-test-gain.vst3/Contents/x86_64-win/gnubase-test-gain.vst3`, a DLL (`arm64-win` on ARM64) |
| Linux | `gnubase-test-gain.clap`, a shared library | `gnubase-test-gain.vst3/Contents/x86_64-linux/gnubase-test-gain.so` (`aarch64-linux` on ARM64) |
| macOS | `gnubase-test-gain.clap/Contents/MacOS/gnubase-test-gain` with `Contents/Info.plist`, a bundle | `gnubase-test-gain.vst3/Contents/MacOS/gnubase-test-gain` with `Contents/Info.plist`, a bundle |

The plugins are GNUbase code: they get the same warnings, sanitizers and clang-tidy checks as everything else. They export only their format's entry points: `clap_entry`, `VSTPluginMain`, or `GetPluginFactory` with `InitDll`/`ExitDll` (Windows), `ModuleEntry`/`ModuleExit` (Linux) or `bundleEntry`/`bundleExit` (macOS). Everything else has hidden visibility; on Linux a version script and on macOS an exported symbols list, both generated by CMake, also hide what the compiler still exports, such as the standard library's template code, and on Windows only what the code marks `dllexport` is exported. A ctest test per plugin checks this with `nm` or `dumpbin` (`check-exports.cmake`).

## Tests that use them

`tests/clap_plugin_tests.cpp` and `tests/vst3_plugin_tests.cpp` load each plugin the way a host does, but into the test process. For CLAP: `clap_entry`, `init` with the plugin's path, the plugin factory, `create_plugin`, `init`, `activate`, `start_processing`, `process`. For VST3: the platform's module entry, `GetPluginFactory`, `createInstance`, `initialize`, `setBusArrangements`, `setupProcessing`, `setActive`, `setProcessing`, `process`. Both check that every plugin but crash and hang loads and processes a block (VST3 also every plugin's bundle layout, the factory's class infos and unique class ids), that the gain is applied from the right sample, that the synth plays notes and its voices end, that the latency is reported and applied and that changing it requests a restart, that loading a state has the host rescan the values, the 1024 parameters and their automation output, and a byte-for-byte state round trip through streams that move only a few bytes per call. For crash and hang they only check that their parameters exist and are off, and that a state with Crash on load or Hang on load On can be saved. The VST3 tests also cover a file stream's short last read, the host notifications after a state load, the reset on activation and when processing stops, the synth's tail, VST3's rule for stepped values and eight points on each of the parameter stress plugin's parameters in one block.

The test executable finds the plugins through `GNUBASE_TEST_PLUGINS_DIR`, set by CMake.

The plugin host tests (`tests/pluginhost_tests.cpp`) run the same plugins in plugin host processes, including hang,
through a format of their own instead of plugin files: `gnubase-test-plugins-static` links every plugin into one
library, with each plugin's `pluginDescriptor()` and `createPlugin()` renamed after the plugin
(`gainPluginDescriptor()`), and `tests/pluginhost/testformat.h` adapts them to the GNUbase plugin API as the format
`test` (`test:gain`, `test:hang`, ...). The test format adds note names, key switches, the render requirement, note-port
and voice-info rescan requests, mono and stereo audio port layouts, port activation, a low-latency mode, a context menu,
remote controls, a fake editor for the Gui extension and a track-info listener, which the tests use to compare those
extensions in process and through a host process. The tests' host, `gnubase-testpluginhost`, is the shipped host's code
plus that format; the tests also create the plugins in the test process through it, to compare the hosted output with
the in-process one. `tests/clap_adapter_tests.cpp` loads the CLAP files through the CLAP adapter (#67), in the test
process and in a plugin host process, and compares each with the same plugin through the test format, bit for bit; the
hosted comparison also checks note ports, remote controls and the render extension, and the side-chain test plugins'
ports and output, configurable layouts and port activation match the test format and pass through host processes.

`tests/vst3_adapter_tests.cpp` loads the VST3 builds through the VST3 adapter (#68): every plugin in the test process, gain compared bit for bit with the same plugin in a plugin host process, the synth's notes, the latency restart, the 1024 parameters and their automation, the state blob through the adapter's `.vstpreset`, crash and hang in a host process, which fails while the test process runs on, and the adapter test plugin's note ports and note names in process and through a host process. The adapter's own VST3 plugin, which covers what these don't (a separate controller, units, programs, MIDI mapping, note expressions, output events), is in `tests/vst3adapter`.
