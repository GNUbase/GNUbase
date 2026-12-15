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

## Tests

- `tests/pluginhost_tests.cpp`: "switching the hosting mode keeps every plugin's state and sound" renders plugins in
  host processes and switches modes and overrides, comparing every plugin's output and state each time; "the hosting
  mode and overrides are user settings restored at startup" sets them through `pluginhost.setMode`,
  `pluginhost.setOverride` and `settings.set`, restarts the engine and checks the restored mode and overrides; "the
  hosting mode is set through engine commands, and the moves are reported" covers the commands and the
  `pluginhost.changed` event.
- `tests/instrumenthosting_tests.cpp` renders an instrument track in every hosting mode through the test plugin host.
- `tests/coverage_tests.cpp` covers the commands' MCP tools and Lua bindings.
