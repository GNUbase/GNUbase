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
- **Events, both ways:** notes (on, off, choke, end), the seven common note expressions (CLAP has no others, so GNUbase's MIDI expressions and plugins' own are dropped) with their note match, their values kept in CLAP's ranges and values that are no finite numbers dropped (a volume of 0 stays 0, for silence, though CLAP's range starts just above it: the value is a gain, and no smallest gain is defined that could stand for silence), parameter values and modulation with their note match and the parameter's cookie, gestures (outputs), MIDI 1.0, MIDI 2.0 and system exclusive messages, and the live and don't-record flags. Output transport events and events of other spaces are ignored.
- **MIDI 2.0 note-on attributes** (#1862): a `NoteOn` event with an orchestral articulation profile attribute goes as
  a `CLAP_EVENT_MIDI2` MIDI 2.0 note-on packet (its type in word 0's low byte, its 16-bit data in word 1's low 16 bits)
  when the plugin's note input port supports the MIDI 2.0 dialect; otherwise the attribute is dropped and the note goes
  as a CLAP note event.
- **MIDI 2.0 per-note messages from a plugin** (#1516): a per-note pitch bend and the registered per-note controllers of
  the table below come back as note expressions of their channel and key; other packets stay packets. The engine's
  plugin slots don't take expressions from hosted plugins yet.
- **Note dialects:** a note input port that takes CLAP notes gets them, whatever it prefers, since they carry note ids and
  every expression. For a port that takes only MIDI, `NoteConverter` (`src/pluginhost/noteconverter.h`, for every
  format's adapter) turns the port's notes, expressions and MIDI messages into the dialect the port prefers, else into
  the richest it takes. The dialects are read at activation; a reset forgets the sounding notes.

  | | MIDI 1.0 | MPE | MIDI 2.0 |
  |---|---|---|---|
  | notes | on their channel (none: 1) | one of the lower zone's 15 member channels each: the one with the fewest notes, then the one unused for longest | on their channel, with 16-bit velocities and the articulation attribute |
  | choke | note-off | note-off | note-off |
  | tuning | dropped | pitch bend, 48 semitones | per-note pitch bend, 48 semitones |
  | pressure | poly pressure | channel pressure | poly pressure |
  | brightness | dropped | CC 74 | per-note controller 74 |
  | volume, pan, vibrato, expression | dropped | dropped | per-note controllers 7, 10, 77 and 11 |
  | MIDI 1.0 messages | as they are | channel messages on the manager channel, poly pressure to its note | scaled up |
  | MIDI 2.0 packets | scaled down; per-note ones dropped | scaled down, then as above; per-note ones as the expressions they are | as they are |

  Expressions that would change every note of a MIDI 1.0 channel are dropped. A note that starts on a channel and key
  that already sound ends that note first, and a note-off for a note that doesn't sound sends nothing. The first event
  after activation or a reset sets the MPE zone up (RPN 6). In MIDI 2.0, the first note on each channel after
  activation or a reset first sets the range of its per-note pitch bend to 48 semitones (registered controller 0/7), as
  MIDI 2.0 has no default for it. Per-note controllers and pitch bend stay set for a key after its note ends, so a
  per-note management message (detach and reset) goes before every note-on: the new note starts with the defaults and
  the last one's release keeps its expression. Notes that come as MIDI 2.0 packets get neither message, since their
  source may have set their controllers ahead of them.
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
  parameters), GNUbase's own low-latency mode (`org.gnubase.low-latency/1`, declared in `src/plugin/clap/lowlatency.h`,
  for plugins that opt in, [plugin-extensions.md](../plugin-extensions.md)), context menus (the plugin's entries for its whole editor or one parameter: entries, check entries,
  separators and submenus; titles and other kinds the wrapper cannot represent are refused through the builder's
  `supports`), render, track info and editors.
- **Editors (`clap.gui` as the wrapper's `Gui`):** floating editors for Win32, Cocoa, X11 and Wayland, and embedded ones
  for Win32, the one window API the host process has frame windows for so far
  ([plugin-editor-windows.md](plugin-editor-windows.md)). `can_resize`, `adjust_size`, `set_size` and `set_parent` are
  embedded-only in CLAP (`!floating`), so for a floating editor the adapter does not call them and `guiCanResize`,
  `guiAdjustSize`, `guiSetSize` and `guiSetParent` return false; `get_resize_hints` is never asked. Create and destroy,
  scale, size, show and hide map one to one. For a floating editor, `suggest_title` is called with the plugin's
  descriptor name after creation when the plugin offers it, and `set_transient` maps Win32, Cocoa and X11 handles from
  the wrapper's `WindowHandle`; a Wayland handle of another process is an xdg-foreign string that `clap_window_t` has no
  field for, so it returns false.
- **The host (`clap_host_t`):** thread check, params, latency, tail, voice info, state, preset load, audio ports,
  surround and ambisonic changes (both ask for an audio port rescan), note ports, key names (`note-name`), context
  menus, gui, timers, POSIX file descriptor watches and track info.
  - `clap_host_track_info` reads the host's `HostTrackInfo` and fills the track name, an opaque RGB color, the audio
    channel count and the bus flag (`IS_FOR_BUS`); `audio_port_type` is unspecified and `get` returns false when the
    host has no track info. `clap_plugin_track_info` (also its draft id) is the wrapper's `TrackInfoListener`:
    `trackInfoChanged` calls the plugin's `changed` callback on the main thread. A plugin without the extension gets no
    listener.
  - `clap_host_gui` routes `request_resize`, `request_show`, `request_hide` and `closed` to the host's `HostGui`
    extension on the main thread, deferring calls from other threads through `request_callback`; off the main thread the
    request answers true as CLAP's asynchronous acknowledgement, and a call's size or closed state waits with its
    pending state in one atomic value. `resize_hints_changed` has no `HostGui` equivalent and is ignored. In a host
    process the stub applies these to an embedded editor's frame and sends them as notifications, and the proxy passes
    them to the engine's `HostGui` in `refresh`, which updates the slot's tracked editor and announces the change.
  - The main thread is the thread that made the instance. The audio thread is whichever thread runs one of its [audio]
    calls, and a parameter flush of an active plugin, as CLAP's flush is an audio-thread call while the plugin is
    active.
  - `request_restart`, `request_process`, `request_callback` and the params' `request_flush` go to the `plugin::Host`
    at once.
  - Calls that CLAP allows only on the main thread (parameter, audio port and note port rescans, latency, tail, voice
    info and key name changes, a dirty state) wait for the next `onMainThread` when the plugin makes them on another
    thread; the adapter asks the host for that callback. The plugin's `on_main_thread` runs only after it asked for a
    callback itself.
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
  - `clap_host_log` writes the plugin's messages, with its name before them, to the host process's log through the
    real-time logger, so a plugin may log on any thread. Fatal errors and reports that the host or the plugin
    misbehaves are logged as errors.
  - Clearing a parameter's automation or modulation does nothing: the engine keeps none for a parameter that goes away.

## Not yet

Embedded editors on macOS and X11, key forwarding (`guiKeyUnhandled`), resize hints through the wrapper and Wayland
transient handles wait for #69. Also not mapped: `audio-ports-config` (a plugin's list of whole port configurations;
layouts are requested through `configurable-audio-ports` only) and the thread pool ([plugin-api.md](../plugin-api.md),
open questions). The engine's plugin slots do not implement `HostContextMenu` and `HostMenuPopup` yet, so a plugin in a
project is not offered the host's context menu; the way there through a host process exists (#2741). The engine's remote
proxy now carries configurable ports, port activation, voices, track info, context menus, presets, remote controls, gui
and low-latency for the adapters that implement them (#283, #72).

## Tests

`tests/noteconverter_tests.cpp` checks every row of the note dialect table, that more notes than the converter has voices
leave none hanging, and MPE's channel choice. The adapter tests below check that a recording plugin that takes only
MIDI 1.0, MPE or MIDI 2.0 gets its notes that way, in order with parameters and system exclusive messages, that every
note ends in a block full of events, that a plugin's log messages reach the log, and GNUbase's low-latency extension
(a plugin without it or without one of its functions, refusal, not while active).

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
fake editor's `Gui` mapping, sizes, embedded editors' parent and resizing, that floating editors are not resized by the
host, transient handles and host requests, and that destroying a plugin destroys its open editor first. The side-chain
test plugins' ports and output, configurable layouts and port activation match the test format, and configurable ports
and activation pass through a host process in every hosting mode. `tests/clap_plugin_tests.cpp` checks the test plugins'
fake `clap.gui` editor directly through `clap_entry`. `tests/pluginhost_tests.cpp` checks that the host process serves a
plugin's timers and file descriptor watches from its main loop, and that presets and remote controls pass through a host
process in every hosting mode. `tests/pluginparameters_tests.cpp` runs the parameter stress plugin through a host
process and checks that its gestures arrive with their sample offsets and one gesture id per begin, change and end
([automation.md](automation.md)). Crash and hang are only described in the test process, never processed there.
