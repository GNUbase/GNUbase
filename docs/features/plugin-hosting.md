# Plugin hosting

Third-party plugins never run in GNUbase's own process: they run in `gnubase-pluginhost` processes over shared-memory
IPC, as `docs/architecture.md` ("Plugin hosting and IPC") describes. There is no in-process mode.

## Hosting modes

How plugins are grouped into host processes is a user setting, `plugins.hostingMode`: `shared` puts every plugin in
one process, `perVendor` gives each vendor a process, `perPlugin` gives each plugin id a process shared by its
instances, and `perInstance` gives every instance its own. The default is `perVendor` until #76 decides by benchmark.
A plugin can have a mode of its own in `plugins.hostingOverrides`, an object by plugin id, e.g. `perInstance` to
isolate an unstable plugin. Both settings are restored when GNUbase starts, before any plugin loads.

`pluginhost.get` returns `mode`, `defaultMode`, `overrides`, `hosts` and `deactivated`. `pluginhost.setMode` changes
the mode, and `pluginhost.setOverride` sets or removes (with `null`) one plugin's override; both save the user setting
and return at once. Plugins whose process changes move on the plugin job thread with their state, between two blocks,
so they keep sounding the same; `pluginhost.changed` follows when the moves are done, with any plugin that could not
move in `errors`. Changing the settings with `settings.set` or `settings.reset` applies the same moves through
`Engine::applySettings`, so settings files, MCP and Lua scripts all reach the host manager.

## Performance

`gnubase-bench --case pluginHosts` (#76) runs eight instances of `test:gain` through the test plugin host in every
hosting mode, over four vendor labels so the modes group them into 1, 4, 1 and 8 processes. It processes blocks of 32,
64 and 128 frames at 48 kHz on one audio thread and reports microseconds per instance and block and the graph's
real-time factor for all eight instances. No budget is enforced and no test fails on the numbers. Release build, a
16-core desktop processor, Windows 11, median of five runs:

| Hosting mode | Processes | 32 frames | 64 frames | 128 frames |
|---|---|---|---|---|
| `shared` | 1 | 21.2 µs (3.9x real time) | 20.5 µs (8.1x) | 21.3 µs (15.7x) |
| `perVendor` | 4 | 18.4 µs (4.5x) | 18.9 µs (8.8x) | 19.0 µs (17.6x) |
| `perPlugin` | 1 | 21.1 µs (3.9x) | 21.7 µs (7.7x) | 21.5 µs (15.5x) |
| `perInstance` | 8 | 16.7 µs (5.0x) | 17.0 µs (9.8x) | 18.2 µs (18.3x) |

The modes stay within run-to-run variation of each other, and the round trip grows only a little from 32 to 128 frames.
There is no asynchronous mode: a block is still answered within the same cycle.

## CLAP adapter

The CLAP adapter (`src/pluginhost/clap`, #67) maps CLAP plugins onto the plugin API ([plugin-api.md](../plugin-api.md));
[clap-adapter.md](clap-adapter.md) has the full mapping. Its `Gui` extension covers floating editors: supported window
APIs, create and destroy, scale, size, resizing, show and hide, the transient owner (Win32, Cocoa and X11) and a title
suggested from the plugin name; `get_resize_hints` only decides whether `guiCanResize` is true. `clap_host_gui`
requests (`request_resize`, `request_show`, `request_hide`, `closed`) go to the host's `HostGui` extension, deferred to
the main thread when the plugin calls them on another, and cross host processes as notifications to the engine's
`HostGui`. Embedded editors and parenting, key forwarding (`guiKeyUnhandled`), resize hints through the wrapper,
Wayland transient handles, real editor windows and frames, and the engine UI's receiver of `HostGui` wait for the
editor windows of #69.

## Tests

- `tests/clap_plugin_tests.cpp` ("the CLAP test plugins' fake editor reports sizes and asks the host to resize and
  close"): loads the CLAP test plugins through `clap_entry` and checks the fake `clap.gui` editor's APIs, sizes,
  resizing, window handles and host requests.
- `tests/clap_adapter_tests.cpp` ("a CLAP plugin's editor passes the adapter and its requests reach the host", "a CLAP
  test plugin's editor passes through a host process in every hosting mode"): checks the adapter's `Gui` mapping and
  floating-only creation, sizes and resizing, transient handles and that `clap_host_gui` requests reach the host or are
  deferred from other threads, and checks the test plugin's editor through the proxy in every hosting mode.
- `tests/pluginhost_tests.cpp`: "switching the hosting mode keeps every plugin's state and sound" renders plugins in
  host processes and switches modes and overrides, comparing every plugin's output and state each time; "the hosting
  mode and overrides are user settings restored at startup" sets them through `pluginhost.setMode`,
  `pluginhost.setOverride` and `settings.set`, restarts the engine and checks the restored mode and overrides; "the
  hosting mode is set through engine commands, and the moves are reported" covers the commands and the
  `pluginhost.changed` event; "the plugin host benchmark runs every hosting mode at every block size" runs
  `gnubase-bench --quick --case pluginHosts` and checks the modes' host process counts and that every measurement is a
  positive number.
- `tests/pluginhost_tests.cpp` ("remote controls pass through a host process in every hosting mode"): compares a
  plugin's remote control pages in process and through a host process in every hosting mode, and reads them from the
  proxy's cache after the host process is gone.
- `tests/pluginhost_tests.cpp` ("the gui extension reaches a plugin in every hosting mode", "plugin.openEditor and
  plugin.closeEditor drive an editor in every hosting mode", "a checked plugin checks the gui extension"): compares
  every `Gui` call in process and through the test plugin host in every hosting mode, drives the test format's fake
  editor with `plugin.openEditor` and `plugin.closeEditor` and checks their events, and checks that a host crash while
  an editor is open leaves GNUbase running.
- `tests/pluginhost_tests.cpp` ("low-latency mode passes through a host process in every hosting mode"): compares
  the low-latency mode in process and through a host process in every hosting mode, checks that it moves with a
  plugin to another host process, and checks the `CheckedPlugin` rules.
- `tests/pluginhost_tests.cpp` ("the remote proxy covers every plugin extension id of the API"): checks that every
  plugin extension in the plugin API is present in process and through the proxy.
- `tests/instrumenthosting_tests.cpp` renders an instrument track in every hosting mode through the test plugin host.
- `tests/coverage_tests.cpp` covers the commands' MCP tools and Lua bindings.
