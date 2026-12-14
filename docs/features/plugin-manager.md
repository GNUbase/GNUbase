# Plugin manager

The plugin manager window (#117, reference manual pp. 999–1006) manages the plugins GNUbase knows: the list per
format, the plug-in collections, hidden plugins, the blocklist and each plugin's information. Its engine side is the
`plugins.*` commands in `src/engine/plugins/pluginmanager.{h,cpp}`; the window itself is the UI's and only talks to
them. The plugin scan (#66) is a separate ticket: until it lands, the known plugins are the built-in ones and every
third-party plugin that a plugin host process created, which `HostManager::onPluginLoaded` reports to the plugin
manager. The blocklist is also written when a plugin fails twice in its host process (#65,
[plugin-recovery.md](plugin-recovery.md)), through `PluginManager::blocklist`, the one function the scan can reuse.

## The known plugins

`plugins.get` returns the window's whole state: `formats`, the formats of the known plugins, and `plugins`, each with
its `id` (`<format>:<format id>`), `format`, `formatId`, `name`, `vendor`, `version`, `path` (empty for a built-in),
`kind` (`effect`, `instrument`, `note-effect` or `other`, from the descriptor's features), `features`, `hidden`,
`blocklisted` and the `collections` of its kind it is in, sorted by format, then name. `plugins.info` takes one
`plugin` id and returns the same, plus `instances`, how many of it run in plugin host processes. An unknown id fails
with `no plugin <id>`.

`plugins.changed` announces every change: `plugins` with the entries that changed (their `hidden` or `blocklisted`
flag, or just `id` and `blocklisted: false` for a reactivated one), `collections` with one kind's state for a
collection change, and `added` with the ids of plugins that became known, which the engine broadcasts when a host
process creates a plugin.

## Hiding and the blocklist

`plugins.setHidden` takes a `plugin` id and `hidden`: a hidden plugin (reference manual p. 1005) stays out of the
plugin selectors and is grayed out in the collections, which still hold it. `plugins.reactivate` takes `plugins`
ids off the blocklist (pp. 1005–1006); each must be on it. The scan (#66) then rescans them, so until it does they
stay unknown to `plugin.insert`.

Both are user settings: `plugins.hidden`, the hidden ids, and `plugins.blocklist`, the blocklisted plugins with
their `id`, `path` and `reason`. A blocklisted plugin is installed but not loaded, so it is on the blocklist and out
of the Default collections, not in the list. `PluginManager::blocklist` writes an entry unless its id is there
already and emits `plugins.changed`; the plugin host manager calls it when a plugin fails twice
([plugin-recovery.md](plugin-recovery.md)), with the file and the reason the engine reported.

## What the selectors offer

`plugin.insert` refuses a plugin that is hidden or outside its kind's active collection
(`PluginManager::offered`). `processor.list` stays complete — the drum machine and sampler panels, the instruments'
Programs and the control panels read parameters from it, also for plugins the selectors don't offer — but each
processor has an `offered` flag saying whether the selectors offer it. The pickers that insert plugins list only the
offered ones: the inspector's insert effect selector and the add track dialog's instrument choice. A slot or track
that already holds a plugin the manager no longer offers still shows its name and control panel.

## Collections

Collections are per kind of plugin (pp. 1000–1004): `effect`, `instrument`, `note-effect` and `other` each have their
own set of collections and their own active collection, each with a Default. Only the active collection's plugins
are shown in that kind's selectors. A collection's `entries` are an ordered list of `{"type": "plugin", "id": ...}`,
`{"type": "folder", "name": ..., "plugins": [...]}` and `{"type": "separator"}`; plugin ids the engine doesn't know
stay, grayed out.

- `plugins.collectionAdd` `kind` `name`, and `all: true` for every known plugin of the kind or `copy` for another of
  the kind's collections (`Default` for the default one).
- `plugins.collectionActivate` `kind` `name`.
- `plugins.collectionRename` `kind` `name` `newName`, except the Default one.
- `plugins.collectionRemove` `kind` `name`, except the Default one; if it was the kind's active one, the Default
  becomes active.
- `plugins.collectionSetEntries` `kind` `name` `entries`, the whole ordered list, as the window's drag and drop leaves
  it.

The Default collection of a kind always holds every known plugin of the kind that is not blocklisted: its stored
entries first, then every plugin found later appended (p. 999), so a plugin a host process creates or the scan finds
joins it even after its entries were set.

The collections are the `plugins.collections` user setting, one part per kind: `active` and `collections`, the
entries by name. All the commands emit `plugins.changed` with the changed kind's collections and active one, and
change the setting with `Engine::modifySetting`, so another GNUbase process's changes stay.

## Tests

- `tests/pluginmanager_tests.cpp`: `plugins.get` with the built-in plugins and a Default per kind, `plugins.info`,
  hiding with the settings file read back after a restart — the hidden built-in keeps its `processor.list` entry with
  `offered` false while `plugin.insert` refuses it —, blocklisting and reactivating, the collections' commands per
  kind with their errors and events — activating an effect collection leaves the instruments' active one alone, and
  `all` takes only its kind —, the test plugins (`test:gain`, `test:synth`) loaded through the tests' plugin host, and
  a plugin found after the Default's entries were set joining it.
- `tests/inspector_tests.cpp`: the insert effect selector leaves out an effect hidden through `plugins.setHidden`
  while it is open, while a loaded slot keeps its name and panel; shown again, the selector lists it again.
- `tests/addtrack_tests.cpp`: the add track dialog's instrument choice leaves out an instrument hidden through
  `plugins.setHidden`, and lists it again once it is shown.
- `tests/mcptools_tests.cpp`: an MCP client lists the known plugins with `plugins.get` and inserts the built-in test
  effect it finds; see [plugin-slots.md](plugin-slots.md).
- `tests/pluginhost_tests.cpp`: a plugin that fails twice in its host process is put on the blocklist with its reason
  (see [plugin-recovery.md](plugin-recovery.md)).
- `tests/coverage_tests.cpp` covers every command's MCP tool and Lua binding.
