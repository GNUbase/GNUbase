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
- **MIDI 2.0 note-on attributes** (#1862): a `NoteOn` event with an orchestral articulation profile attribute goes as
  a `CLAP_EVENT_MIDI2` MIDI 2.0 note-on packet (its type in word 0's low byte, its 16-bit data in word 1's low 16 bits)
  when the plugin's first note input port supports the MIDI 2.0 dialect; otherwise the attribute is dropped and the note
  goes as a CLAP note event.
- **Extensions:** audio ports (mono, stereo, surround and ambisonic layouts, with the main and optional flags; a
  surround port whose CLAP channel map is not strictly ascending is reported as `Other`, since the wrapper's speaker
  masks are in WAVE order), configurable audio ports (mono and stereo requests, surround speaker masks as channel maps
  and ambisonic ACN/SN3D requests, all or none, announced with `HostAudioPorts`), port activation
  (`audio-ports-activation`; `can_activate_while_processing` is asked on the main thread at activation and cached for
  the audio-thread switch that `audioPortsActivatableWhileProcessing` maps to), note ports (CLAP's dialect bits are
  GNUbase's), note names, parameters (flags, module, stepped and enum, values, texts, flush), state (the plugin's own
  stream, with the state context where the plugin has the extension), presets (the entry's `preset-discovery-factory/2`
  providers declare locations and filetypes; their metadata becomes `PresetInfo`s for this plugin, with the location
  flags inherited when a preset sets none, and `preset-load/2` loads one by location and load key; internal presets have
  an empty location and the plugin location kind), latency, tail (in samples, so read again for each activation;
  `INT32_MAX` and more is infinite), voices (count, capacity and overlapping notes), remote controls (pages of eight
  parameters), context menus (the plugin's entries for its whole editor or one parameter: entries, check entries,
  separators and submenus; titles and other kinds the wrapper cannot represent are refused through the builder's
  `supports`), render, track info and editors.
- **Editors (`clap.gui` as the wrapper's `Gui`):** floating editors only for now: `is_api_supported` and `create` are
  called with CLAP's API name for Win32, Cocoa, X11 or Wayland and floating true. Embedded creation, `set_parent` and
  host-driven resizing wait for the editor window design of #69: `can_resize`, `get_resize_hints`, `adjust_size` and
  `set_size` are embedded-only in CLAP (`!floating`), so the adapter does not call them on floating editors and the
  wrapper's `guiCanResize`, `guiAdjustSize` and `guiSetSize` return false. Create and destroy, scale, size, show and
  hide map one to one. `suggest_title` is called with the plugin's descriptor name after creation when the plugin
  offers it, and `set_transient` maps Win32, Cocoa and X11 handles from the wrapper's `WindowHandle`; a Wayland handle
  of another process is an xdg-foreign string that `clap_window_t` has no field for, so it returns false.
- **The host (`clap_host_t`):** thread check, params, latency, tail, voice info, state, preset load, audio ports,
  surround and ambisonic changes (both ask for an audio port rescan), note ports, context menus, gui, timers, POSIX file
  descriptor watches and track info.
  - `clap_host_track_info` reads the host's `HostTrackInfo` and fills the track name, an opaque RGB color, the audio
    channel count and the bus flag (`IS_FOR_BUS`); `audio_port_type` is unspecified and `get` returns false when the
    host has no track info. `clap_plugin_track_info` (also its draft id) is the wrapper's `TrackInfoListener`:
    `trackInfoChanged` calls the plugin's `changed` callback on the main thread. A plugin without the extension gets no
    listener.
  - `clap_host_gui` routes `request_resize`, `request_show`, `request_hide` and `closed` to the host's `HostGui`
    extension on the main thread, deferring calls from other threads through `request_callback`; off the main thread the
    request answers true as CLAP's asynchronous acknowledgement, and a call's size or closed state waits with its
    pending state in one atomic value. `resize_hints_changed` has no `HostGui` equivalent and is ignored. In a host
    process the stub acknowledges these and sends them as notifications, and the proxy passes them to the engine's
    `HostGui` in `refresh`, which updates the slot's tracked editor and announces the change; the UI follows the
    events when its editor windows exist (#69).
  - The main thread is the thread that made the instance. The audio thread is whichever thread runs one of its [audio]
    calls, and a parameter flush of an active plugin, as CLAP's flush is an audio-thread call while the plugin is
    active.
  - `request_restart`, `request_process`, `request_callback` and the params' `request_flush` go to the `plugin::Host`
    at once.
  - Calls that CLAP allows only on the main thread (parameter, audio port and note port rescans, latency, tail and voice info
    changes, a dirty state) wait for the next `onMainThread` when the plugin makes them on another thread; the adapter
    asks the host for that callback. The plugin's `on_main_thread` runs only after it asked for a callback itself.
  - `clap_host_context_menu` maps the host's `HostContextMenu`: `populate` adds the host's entries to the plugin's
    builder (a checked entry as CLAP's check entry), `perform` and `popup` pass on the action and the position (the
    screen index is ignored), and `can_popup` asks the host. If the plugin has entries of its own for the target and
    the host has `HostMenuPopup`, `popup` shows them below the host's, and the chosen one runs with the plugin's
    `perform`, unless the editor was destroyed or another popup opened meanwhile. The entries are prepared as for VST3
    (`src/pluginhost/popupitems.h`): balanced submenus, at most 1024 items, and labels of at most 1024 bytes, cut at a
    character, with a question mark for each byte that isn't valid UTF-8. Calls off the main thread answer false
    without reaching the host, and the extension is offered only when the host has `HostContextMenu`.
  - Timers and file descriptor watches are the host process's own (`HostTimers` and `HostFileDescriptors` in the plugin
    API): the main loop registers them, fires `on_timer`, and polls ready descriptors for `on_fd`, so they never cross
    to the engine. On Windows the adapter offers no `posix-fd-support`, since Windows has no POSIX descriptors.
  - Clearing a parameter's automation or modulation does nothing: the engine keeps none for a parameter that goes away.

## Not yet

Embedded editors and parenting, real editor windows and frames, key forwarding (`guiKeyUnhandled`), resize hints
through the wrapper, Wayland transient handles and the UI's `HostGui` receiver wait for #69. Also not mapped:
the host's log, and the GNUbase low-latency extension (#154 decides how plugins opt in). The remote stub and the engine
do not implement `HostContextMenu` and `HostMenuPopup` yet, so a plugin in a host process is not offered the host's
context menu (#2741). The engine's remote proxy now carries configurable ports, port activation, voices, track info,
context menus, presets, remote controls, gui and low-latency for the adapters that implement them (#283, #72).

## Tests

`tests/clap_adapter_tests.cpp` loads each CLAP test plugin (gain, synth, latency, paramstress, stateblob) through the
adapter and compares it with the same plugin through the test format, bit for bit: in the test process (descriptions,
audio and output events of 40 blocks with parameter changes and notes) and through the shipped host's CLAP format in a
plugin host process; the hosted comparison also checks note ports, remote controls, context menus, the render
extension and voice info. The test plugins' context menus match the test format's, and the test plugin's editor and
context menu pass through a host process in every hosting mode. It also checks the state round trip, latency and
restart requests, the tail, the absence of allocations while processing, preset discovery of the wrapped test plugins
and of preset files (flags, plugin ids, extensions and loading by location and key), and, with a recording CLAP plugin,
every conversion, the thread check, which host calls wait for the main thread, that `can_activate_while_processing` is
asked on the main thread, note names and remote controls, context menus both ways (entries, check entries, separators,
submenus, titles refused through `supports`, and failures clearing the list), the plugin's own entries in the host's
popup (the choice, closing, refusal, replacement, `guiDestroy`, and entries that arrive balanced, limited and as valid
UTF-8), track info in both directions (including the draft extension id), the timers and file descriptor watches the
plugin asks its host for, audio port layout requests (mono, stereo, surround channel maps and ambisonic configs, refused
requests), surround and ambisonic port reporting (including an out-of-order surround map reported as `Other`), and the
fake editor's `Gui` mapping, sizes, that floating editors are not resized by the host, transient handles and host
requests, and that destroying a plugin destroys its open editor first. The side-chain test plugins' ports and output,
configurable layouts and port activation match the test format, and configurable ports and activation pass through a
host process in every hosting mode. `tests/clap_plugin_tests.cpp` checks the test plugins' fake `clap.gui` editor
directly through `clap_entry`. `tests/pluginhost_tests.cpp` checks that the host process serves a plugin's timers and
file descriptor watches from its main loop, and that presets and remote controls pass through a host process in every
hosting mode. `tests/pluginparameters_tests.cpp` runs the parameter stress plugin through a host process and checks that
its gestures arrive with their sample offsets and one gesture id per begin, change and end
([automation.md](automation.md)). Crash and hang are only described in the test process, never processed there.