# CLAP adapter

The plugin host's CLAP adapter (#67, `src/pluginhost/clap`) is the only code that talks to CLAP plugins. It adapts them to the GNUbase plugin API ([plugin-api.md](../plugin-api.md)), which is modeled on CLAP, so the mapping is thin.

## Loading

- The format `clap` (`makeClapFormat()`, in `builtinFormats()`) loads a `.clap` file: a shared library on Windows and Linux, on macOS the executable in the bundle's `Contents/MacOS`, named as the bundle.
- A file's `clap_entry` is initialized once with the file's path while any factory or plugin made from it lives, and deinitialized before the library is unloaded (`clap::Module`).
- The plugin factory's plugins get the ids `clap:<CLAP id>`, with CLAP's feature names, vendor and version as they are.
- `makeClapFactory()` takes an entry that is already in memory; the tests use it for a recording plugin.

## What is mapped

- **Lifecycle:** init, activate and deactivate, start and stop processing, reset, destroy; `setProcessMode` sets the render extension's mode (offline for offline blocks, real time for real-time and prefetch blocks).
- **Process:** audio buffers per port with their constant masks both ways, steady time, and CLAP's process status. The first transport segment is the block's `clap_event_transport`, each further one a transport event at its offset, before the events at that offset. Positions in beats are quarter notes. The seconds timeline (the song position in seconds) is claimed only while the cycle is off, since the loop's seconds would need the tempo map.
- **Events, both ways:** notes (on, off, choke, end), the seven common note expressions (CLAP has no others, so GNUbase's MIDI expressions and plugins' own are dropped), parameter values and modulation with their note match and the parameter's cookie, gestures (outputs), MIDI 1.0, MIDI 2.0 and system exclusive messages, and the live and don't-record flags. Output transport events and events of other spaces are ignored.
- **Extensions:** audio ports (mono and stereo layouts, the main flag), note ports (CLAP's dialect bits are
  GNUbase's), note names, parameters (flags, module, stepped and enum, values, texts, flush), state (the plugin's own
  stream, with the state context where the plugin has the extension), presets (the entry's `preset-discovery-factory/2`
  providers declare locations and filetypes; their metadata becomes `PresetInfo`s for this plugin, with the location
  flags inherited when a preset sets none, and `preset-load/2` loads one by location and load key; internal presets
  have an empty location and the plugin location kind), latency, tail (in samples, so read again for each activation;
  `INT32_MAX` and more is infinite), remote controls (pages of eight parameters) and render.
- **The host (`clap_host_t`):** thread check, params, latency, tail, state, preset load, audio ports, note ports, timers
  and POSIX file descriptor watches.
  - The main thread is the thread that made the instance. The audio thread is whichever thread runs one of its [audio]
    calls, and a parameter flush of an active plugin, as CLAP's flush is an audio-thread call while the plugin is
    active.
  - `request_restart`, `request_process`, `request_callback` and the params' `request_flush` go to the `plugin::Host`
    at once.
  - Calls that CLAP allows only on the main thread (parameter, audio port and note port rescans, latency and tail
    changes, a dirty state) wait for the next `onMainThread` when the plugin makes them on another thread; the adapter
    asks the host for that callback. The plugin's `on_main_thread` runs only after it asked for a callback itself.
  - Timers and file descriptor watches are the host process's own (`HostTimers` and `HostFileDescriptors` in the plugin
    API): the main loop registers them, fires `on_timer`, and polls ready descriptors for `on_fd`, so they never cross
    to the engine. On Windows the adapter offers no `posix-fd-support`, since Windows has no POSIX descriptors.
  - Clearing a parameter's automation or modulation does nothing: the engine keeps none for a parameter that goes away.

## Not yet

Editors (#69), configurable ports, port activation, surround and ambisonic layouts, voice info, track info, the host's
log and context menus. The engine's remote proxy now carries configurable ports, port activation, voices, track info,
context menus, presets and remote controls for the adapters that implement them (#283, #72).

## Tests

`tests/clap_adapter_tests.cpp` loads each CLAP test plugin (gain, synth, latency, paramstress, stateblob) through the
adapter and compares it with the same plugin through the test format, bit for bit: in the test process (descriptions,
audio and output events of 40 blocks with parameter changes and notes) and through the shipped host's CLAP format in a
plugin host process; the hosted comparison also checks note ports, remote controls and the render extension. It also
checks the state round trip, latency and restart requests, the tail, the absence of allocations while processing,
preset discovery of the wrapped test plugins and of preset files (flags, plugin ids, extensions and loading by location
and key), and, with a recording CLAP plugin, every conversion, the thread check, which host calls wait for the main
thread, note names and remote controls, and the timers and file descriptor watches the plugin asks its host for.
`tests/pluginhost_tests.cpp` checks that the host process serves a plugin's timers and file descriptor watches from its
main loop, and that presets and remote controls pass through a host process in every hosting mode.
`tests/pluginparameters_tests.cpp` runs the parameter stress plugin through a host process and checks that its gestures
arrive with their sample offsets and one gesture id per begin, change and end ([automation.md](automation.md)). Crash
and hang are only described in the test process, never processed there.
