# Plugin manager

The plugin manager window (#117, reference manual pp. 999–1006) manages the plugins GNUbase knows: the list per
format, the plug-in collections, hidden plugins, the blocklist and each plugin's information. Its engine side is the
`plugins.*` commands in `src/engine/plugins/pluginmanager.{h,cpp}`; the window itself is the UI's and only talks to
them. The plugin scan (#66) and the blocklist it writes are a separate ticket: until the scan lands, the known
plugins are the built-in ones and every third-party plugin that a plugin host process created, which
`HostManager::onPluginLoaded` reports to the plugin manager.

## The known plugins

`plugins.get` returns the window's whole state: `formats`, the formats of the known plugins, and `plugins`, each with
its `id` (`<format>:<format id>`), `format`, `formatId`, `name`, `vendor`, `version`, `path` (empty for a built-in),
`kind` (`effect`, `instrument`, `note-effect` or `other`, from the descriptor's features), `features`, `hidden`,
`blocklisted` and the `collections` it is in, sorted by format, then name. `plugins.info` takes one `plugin` id and
returns the same, plus `instances`, how many of it run in plugin host processes. An unknown id fails with `no plugin
<id>`.

`plugins.changed` announces every change: `plugins` with the entries that changed (their `hidden` or `blocklisted`
flag, or just `id` and `blocklisted: false` for a reactivated one), `collections` with `activeCollection` for a
collection change, and `added` with the ids of plugins that became known, which the engine broadcasts when a host
process creates a plugin.

## Hiding and the blocklist

`plugins.setHidden` takes a `plugin` id and `hidden`: a hidden plugin (reference manual p. 1005) stays out of the
plugin selectors and is grayed out in the collections, which still hold it. `plugins.reactivate` takes `plugins`
ids off the blocklist (pp. 1005–1006); each must be on it. The scan (#66) then rescans them, so until it does they
stay unknown to `plugin.insert`.

Both are user settings: `plugins.hidden`, the hidden ids, and `plugins.blocklist`, the blocklisted plugins with
their `id`, `path` and `reason`. A blocklisted plugin is installed but not loaded, so it is on the blocklist and out
of the Default collection, not in the list.

## Collections

In collections (pp. 999–1004), only the active one's plugins are shown in the selectors. The Default collection is
always there and cannot be renamed or deleted; until its entries are set, they are every known plugin that is not
blocklisted, sorted by name. A collection's `entries` are an ordered list of `{"type": "plugin", "id": ...}`,
`{"type": "folder", "name": ..., "plugins": [...]}` and `{"type": "separator"}`; plugin ids the engine doesn't know
stay, grayed out.

- `plugins.collectionAdd` `name`, and `all: true` for every known plugin or `copy` for another collection's entries
  (`Default` for the default one).
- `plugins.collectionActivate` `name`.
- `plugins.collectionRename` `name` `newName`, except the Default one.
- `plugins.collectionRemove` `name`, except the Default one; if it was active, the Default becomes active.
- `plugins.collectionSetEntries` `name` `entries`, the whole ordered list, as the window's drag and drop leaves it.

The collections are the `plugins.collections` user setting: `active` and `collections`, the entries by name. All the
commands emit `plugins.changed` with the new collections and active one, and change the setting with
`Engine::modifySetting`, so another GNUbase process's changes stay.

## Tests

- `tests/pluginmanager_tests.cpp`: `plugins.get` with the built-in plugins, `plugins.info`, hiding with the
  settings file read back after a restart, blocklisting and reactivating, the collections' commands with their
  errors and events, and the test plugins (`test:gain`, `test:synth`) loaded through the tests' plugin host, which
  join the known plugins of their format with their instances counted.
- `tests/coverage_tests.cpp` covers every command's MCP tool and Lua binding.
