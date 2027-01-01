# Plugin manager

The plugin manager window (#117, reference manual pp. 999–1006) manages the plugins GNUbase knows: the list per
format, the plug-in collections, hidden plugins, the blocklist and each plugin's information. Its engine side is the
`plugins.*` commands in `src/engine/plugins/pluginmanager.{h,cpp}`; the window itself is the UI's and only talks to
them. The known plugins are the built-in ones, every third-party plugin that a plugin host process created, which
`HostManager::onPluginLoaded` reports, and every plugin the scan (#66) found. The blocklist is also written when a
plugin fails twice in its host process (#65, [plugin-recovery.md](plugin-recovery.md)), through
`PluginManager::blocklist`, the one function the scan reuses.

## The known plugins

`plugins.get` returns the window's whole state: `formats`, the formats of the known plugins, and `plugins`, each with
its `id` (`<format>:<format id>`), `format`, `formatId`, `name`, `vendor`, `version`, `path` (empty for a built-in),
`kind` (`effect`, `instrument`, `note-effect` or `other`; `analyzer` counts as an effect), `features`, `category` (what
Sort By Category goes by, below), `hidden`, `blocklisted`, `doublePrecision`, `inProject` and the `collections` of its
kind it is in, sorted by format, then name. `plugins.info` takes one `plugin` id and returns the same, plus `instances`,
how many of it run in plugin host processes. An unknown id fails with `no plugin <id>`.

`doublePrecision` says whether the plugin supports 64-bit float processing: a VST3 plugin whose processor takes 64-bit
samples, or a CLAP plugin all of whose audio ports do. Only an instance knows, so the adapters set it in the plugin's
`Descriptor` in `init`, and the scan and the plugin hosts report that one. It is information only: GNUbase processes
32-bit samples. `inProject` says whether the project has the plugin in a slot or as an instrument
(`PluginManager::onInProject`, which the engine answers from the document).

`plugins.changed` announces every change: `plugins` with the entries that changed (their `hidden` or `blocklisted`
flag, or just `id` and `blocklisted: false` for a reactivated one), `collections` with one kind's state for a
collection change, and `added` with the ids of plugins that became known, which the engine broadcasts when a host
process creates a plugin and when a scan found it, and `removed` with the ids of those that a changed file no longer has.

## The plugin scan

`plugins.scan` takes `timeout`, how many milliseconds each file's plugins get to load once its host process has started
(30000 by default; starting the host has the time any plugin host has), and optionally `paths`, the plugin files to
scan. With `paths` it scans those files; without them it scans the standard CLAP, VST3 and, on Linux, LV2 and, on macOS,
Audio Unit folders of the operating system, those of 32-bit plugins included, the folders in the `CLAP_PATH` and
`LV2_PATH` environment variables and the folders in the `plugins.folders` user setting, recursively, each folder once
even if a link gives it a second path, taking every `.clap` and `.vst3` file and bundle and every `.lv2` bundle on Linux
and `.component` bundle on macOS as one plugin file. VST2-compatible (FST) plugins have folders of their own, because
their files have the extension of every library: the operating system's standard ones, those in the `VST_PATH`
environment variable and those in the `plugins.fstFolders` user setting (the VST 2 plug-in paths, reference manual p.
1003). There the scan takes every `.dll` (Windows), `.so` (Linux) or `.vst` bundle (macOS); a library that is no plugin
is reported without plugins and doesn't go on the blocklist. A scan of those folders also runs when GNUbase starts,
unless third-party plugins are deactivated (the safe start mode's `--no-third-party-plugins`, reference manual p. 1586),
and stays quiet when it finds no files. `plugins.scan` starts the scan on the plugin scan thread and returns at once
with `started: true`, so the command thread never waits for a host process, and plugin loads on the plugin job thread
never wait for a scan while it runs. Each file loads in a short-lived plugin host process of its own, created by
`PluginScanner` from `gnubase-pluginhost --scan` (docs/architecture.md), or from the bridge of the file's architecture
([plugin-bridges.md](plugin-bridges.md)), and the host creates and initializes every plugin in the file in turn. A file
whose plugins crash or hang while they load goes on the blocklist by its path, with `crashed` or `hung` as the reason,
and the scan goes on with the next file. A file that times out or cannot be loaded for another reason goes on it with
the host's error. The plugins a scan finds become known.

A damaged file, or one that is no plugin, fails at once: on Windows the host turns off the system's message about it,
which would hold up the scan until somebody closes it
([plugin-hosting.md](plugin-hosting.md#system-messages-on-windows)).

The `plugins.scanCache` user setting stores each scan result by the file's path, modification time and size. A scan
reuses the result and reports `cached: true` when those match, the entry has the current scan version (`g_scanVersion`),
and it records whether the plug-ins support 64-bit float processing. A file that runs in a bridge has `bridged: true` in
its entry. When a file loads, the scan removes its blocklist entry and announces the change with `plugins.changed`. The
scan removes only its own entry, whose `id` is the file's path. A plug-in blocklisted for failing while it ran stays on
the list through scans and restarts until `plugins.reactivate`.

When GNUbase starts, the plugins of the scan cache are known at once, before a project can be opened: those whose files
are still there and in the folders that the startup scan searches (#2939). Whether a file changed since is for the
startup scan to find out: it confirms the plugins that are the same, and forgets those that the file no longer has or
that no longer load.

A plugin's name, vendor, version, features and id are valid UTF-8 of at most 1024 bytes each, whatever bytes the plugin
gives ([plugin-api.md](../plugin-api.md#a-plugins-texts)), so one odd name doesn't keep the scan from being saved. A
plugin file whose path can't be written in UTF-8, as a name with a Latin-1 byte on Linux, is left out of a scan of
folders, with a warning in the log: its path would keep the cache, the failures and the blocklist from being saved
(#3311).

A file that failed the scan is kept in the `plugins.scanFailures` user setting with its modification time and size. The
scan at startup leaves it out, and so doesn't report it, while it is unchanged and on the blocklist, so a file that
hangs costs its timeout once and not at every start. It is tried again when it changed, when `plugins.scan` or
`plugins.reactivate` asks for it, and at the next start if no plugin host could be started for it, which is not the
file's fault, or if it hung in a scan with a `timeout` below the default, which a slow plugin may do too. A file whose
modification time or size can't be read is loaded at every start. A file that an older GNUbase blocklisted has no such
entry and is tried once more. Taking the file's entry off the blocklist with `plugins.reactivate` drops what was kept of
it. A scan that was queued while the file was failing may still have it in its copy of the cache; that answer is older
than the failure, so the scan leaves the file out of its report. The setting is separate from the blocklist because an
older GNUbase would not accept a blocklist entry with fields it doesn't know, and would drop the whole list.

What a scan finds counts file by file (#2939). As soon as it is done with a file, the engine runs `plugins.check`, which
applies the files that wait on the command thread, where the settings, the scan cache and the known plugins change: it
emits `plugins.changed` with the ids of the plugins that became known and with the blocklist entries it wrote or
removed. So a hanging file doesn't hold back the files before it, a scan that ends with GNUbase keeps what it did, and a
slot that couldn't get its plugin before gets it now ([plugin-slots.md](plugin-slots.md#status-and-events)). When the
scan is done with all files, `plugins.check` emits `plugins.scanned` with `plugins`, one entry per file with its `path`,
`format`, the ids of its `plugins` and whether the cache answered it, and `blocklisted`, the entries it put on the list
with their `id`, `path` and `reason`, and returns the scans that finished in `scans`. A client therefore waits for
`plugins.scanned` after `plugins.scan` returns.

A write of the settings that fails, as on a full disk, in a folder without write access or while another GNUbase holds
the settings' lock for longer than `Store::update` waits, ends neither the scan nor what it found (#3311): the files
that wait are applied all the same, so the plugins work in this run, every scan still reports `plugins.scanned`, and
the report's `warnings` say what couldn't be saved (the cache, the failures or the blocklist), as the log does. A write
covers the files of the call that applies them, which is usually one file, so what it couldn't save waits with each
scan that had a file in that call, once per text, until the scan's end reports it in its `warnings`.

## Hiding and the blocklist

`plugins.setHidden` takes a `plugin` id and `hidden`: a hidden plugin (reference manual p. 1005) stays out of the
plugin selectors, and the collections still hold it (the window's lists show it as Hidden). `plugins.reactivate`
takes `plugins` ids off the blocklist (pp. 1005–1006); each must be on it, and it starts a rescan of their files at
once on the plugin job thread (p. 1005: the reference rescans the plug-in), forcing the scan past the cache, so the
command returns at once and `plugins.scanned` follows: a file that still crashes, hangs or cannot be loaded goes back on the blocklist by
its path, and one that loads comes off it and its plugins become known. The plugin's failures count from zero again
([plugin-recovery.md](plugin-recovery.md)).

Both are user settings: `plugins.hidden`, the hidden ids, and `plugins.blocklist`, the blocklisted plugins with their
`id`, `path` and `reason`. A blocklisted plugin is installed but not loaded, so it is on the blocklist and out of the
Default collections, not in the list. `plugins.folders` lists additional folders to scan, and `plugins.scanCache` holds
what the scan found, by file. `plugins.fstFolders` lists the additional folders of FST plugins. A blocklisted file that was deleted or moved stays listed until it is reactivated, which
has nothing to scan then; a plugin that failed while it ran is listed by its id, so it stays blocklisted when its file
moves. `PluginManager::blocklist` writes an entry unless its id is there already, except that the scan's entry takes the
reason the file failed with last, and emits `plugins.changed` for what it wrote; the plugin host manager calls it when a
plugin fails twice ([plugin-recovery.md](plugin-recovery.md)), with the file and the reason the engine reported.

## What the selectors offer

`plugin.insert` refuses a plugin that is hidden or outside its kind's active collection (`PluginManager::offered`).
`processor.list` stays complete — the drum machine and sampler panels, the instruments' Programs and the control
panels read parameters from it, also for plugins the selectors don't offer — but each processor has an `offered` flag
saying whether the selectors offer it. The pickers that insert plugins list only the offered ones: the insert effect
selector, which lists the offered built-in effects of `processor.list` and the offered third-party effects of
`plugins.get`, and the instrument selector, the add track dialog's instrument choice and the Add Rack Instrument
dialog, which list the offered built-in instruments of `processor.list` and the offered third-party instruments of
`plugins.get`. A slot or track that already holds a plugin the manager no longer offers still shows its name and
control panel.

## Collections

Collections are per kind of plugin (pp. 1000–1004): `effect`, `instrument`, `note-effect` and `other` each have their
own set of collections and their own active collection, each with a Default. Only the active collection's plugins
are shown in that kind's selectors; the insert effect selector and the instrument selector show its order, folders and
separators too. A collection's `entries` are an ordered list of `{"type": "plugin", "id": ...}`,
`{"type": "folder", "name": ..., "plugins": [...]}` and `{"type": "separator"}`; plugin ids the engine doesn't know
stay (the window shows them as unavailable).

- `plugins.collectionAdd` `kind` `name`, and `all: true` for every known plugin of the kind or `copy` for another of
  the kind's collections (`Default` for the default one).
- `plugins.collectionActivate` `kind` `name`.
- `plugins.collectionRename` `kind` `name` `newName`, except the Default one.
- `plugins.collectionRemove` `kind` `name`, except the Default one; if it was the kind's active one, the Default
  becomes active.
- `plugins.collectionSetEntries` `kind` `name` `entries`, the whole ordered list, as the window's drag and drop leaves
  it.

- `plugins.collectionSort` `kind` `by`, Sort By Category or Sort By Vendor (p. 1003), for the Default collection only:
  its plugins go into a folder per `category` or `vendor`, folders and plugins by name in any case. A plugin's category
  is the first of its features that says more than its kind or its channels (`pitch-shifter` is Pitch Shifter), and Other
  without one; the built-in plugins have features for it. Plugins found later follow at the end until it is sorted
  again.
- `plugins.removeUnavailable`, Remove Unavailable Plug-ins from All Collections (p. 1003): takes the plugins that the
  engine doesn't know or that are blocklisted out of every collection of every kind but the Default ones, and returns
  their ids (`removed`). It is refused while a scan runs and when third-party plugins are deactivated: the plugins may
  only be missing for now.

The Default collection of a kind always holds every known plugin of the kind that is not blocklisted: its stored
entries first, then every plugin found later appended (p. 999), so a plugin a host process creates or the scan finds
joins it even after its entries were set.

The collections are the `plugins.collections` user setting, one part per kind: `active` and `collections`, the
entries by name. All the commands emit `plugins.changed` with the changed kind's collections and active one, and
change the setting with `Engine::modifySetting`, so another GNUbase process's changes stay.

## The plug-in report

`plugins.report` returns the plug-in report (p. 1002) as a `text` for troubleshooting: the GNUbase version, the operating
system, the processor (`describeSystem` in `src/platform/systeminfo.h`), every known plugin with its id, vendor, version,
format, file and flags, and the blocklist with its reasons. With `path` it also writes that file.

## The window

Studio > Plug-in Manager (`window.pluginManager`, `resources/ui/plugin-manager.rml`) opens the window; its Lua reads
`plugins.get` and follows `plugins.changed` and `plugins.scanned`, and changes anything only through the commands above.

- **Lists.** A tab per kind (Effects, Instruments, Note Effects, Other) lists the known plugins that are not
  blocklisted, with their vendor, format, version and whether they are hidden. A click on a column's head sorts by it,
  and the search field keeps the plugins whose names contain its text (p. 1002). The display options beside it show all
  plugins, hide those in the active collection of their kind, or show only those that support 64-bit float processing or
  that the active project uses, following the project's changes. The Blocklist tab lists the
  blocklisted plugins with their id, file and reason; Reactivate takes the selected ones off it (p. 1005).
- **Information.** Show Plug-in Information (on by default) shows the selected plugin's name, vendor, version, format,
  file, features, collections and instances, and its Hide check box runs `plugins.setHidden` for the selected plugins
  (p. 1005).
- **Collections.** The pane shows the collections of the tab's kind (the Blocklist tab keeps the last kind): choosing
  one activates it. New Collection, Add All Plug-ins and Copy Collection make a collection named in the name field,
  Rename and Delete Collection change the active one, and for a collection other than the Default, Add Selected puts the
  list's selected plugins at its end or into the selected folder, New Folder (named in the field) and Separator add
  those entries, and Remove takes the selected entries out. Plugins the engine doesn't know, or that are blocklisted,
  show as unavailable. Sort By Category and Sort By Vendor sort the Default collection, and Remove Unavailable Plug-ins
  from All Collections says how many it removed.
- **Drag and drop** (p. 1004). Plugins dragged from the list, the selected ones together, go into a collection other than
  the Default where they are dropped, and the collection's entries are dragged to another place in it: before a row on
  its upper half, after it on its lower half, into a folder on the folder's row below its upper quarter, and to the end
  below the last row. The row shows the place with the state class `drop-before`, `drop-after` or `drop-into`, whose
  colors the themes have. A plugin that the collection holds already moves. A folder takes its plugins along; folders
  and separators dropped into a folder go before or behind it. The window sends the new list with
  `plugins.collectionSetEntries`.
- **Scan.** Scan for New and Blocked Plug-ins runs `plugins.scan`, which the window follows through `plugins.scanned`.
- **Report.** Plug-in Report (the UI command `pluginManager.report`) asks for a file and has `plugins.report` write it.

Not yet: Enable VST 2 Plug-ins and the VST 2 path settings (pp. 1002-1004; the `plugins.fstFolders` user setting has
the folders). The insert effect selector lists the active collection's plugins without its order, folders and separators
(#3089); the instrument selector shows them ([instrument-rack.md](instrument-rack.md)).

## System Component Information

Studio > More Options > System Component Information (`window.systemComponents`, `resources/ui/system-components.rml`,
pp. 572-574) lists what GNUbase has besides its audio plugins, on a tab each: the MIDI effects, the audio codecs and the
project import and export formats. All of them are built in, so they have no files, paths or architecture of their own to
show, and there is nothing to scan again. The engine side is `src/engine/plugins/systemcomponents.cpp`:

- `system.components` lists them with their `id`, `type` (`midi`, `codec`, `project`), `name`, `category`, `vendor`,
  `version`, whether they are `active`, and the `instances` that the project has of a MIDI effect in the MIDI inserts and
  sends, with the names of their `tracks`. A click on the number of instances shows where they are.
- `system.setComponentActive` `id` `active` activates or deactivates a MIDI effect (the user setting
  `plugins.inactiveMidiEffects`). The inspector's MIDI insert and send selectors offer the active ones only
  (`midiEffect.list` tells them by `active`); a slot that has a deactivated effect keeps it and shows it.
- `system.exportComponents` `path` writes the list as XML for archiving and troubleshooting; Export asks for the file (the
  UI command `systemComponents.export`).

## Tests

- `tests/systemcomponents_tests.cpp`: the components with a MIDI effect's instances, deactivating one and what the
  inspector's selectors offer then, the exported XML, and the window.
- `tests/pluginmanager_tests.cpp`: `plugins.get` with the built-in plugins and a Default per kind, `plugins.info`,
  hiding with the settings file read back after a restart — the hidden built-in keeps its `processor.list` entry with
  `offered` false while `plugin.insert` refuses it —, blocklisting and reactivating, the collections' commands per
  kind with their errors and events — activating an effect collection leaves the instruments' active one alone, and
  `all` takes only its kind —, the Default sorted by category and vendor, the unavailable plugins removed from every
  other collection and the refusal in safe mode, the flags for 64-bit float processing and the project's plugins, the
  report's text and file, the test plugins (`test:gain`, `test:synth`) loaded through the tests' plugin host, and
  a plugin found after the Default's entries were set joining it.
- `tests/pluginscan_tests.cpp`: the scan of a crashed, a hung and a normal plugin file in test host processes, reported
  through `plugins.scanned` — the first two go on the blocklist with their reasons and the scan reports all three —,
  that the command returns while the scan still waits and another command runs meanwhile, that
  `plugins.removeUnavailable` is refused until the scan is done, the cache by path, modification time and size, which
  answers for an unchanged file without a host, rescans a file whose size or modification time changed or whose entry
  doesn't tell 64-bit float processing, `plugins.reactivate` rescanning a reactivated plugin's file past the cache, the
  folders
  that a scan without paths uses — the standard folders per OS including the per-user Windows folders, `CLAP_PATH` and
  `plugins.folders` —, the isolation switch that leaves out the standard folders and `CLAP_PATH`, a scan without paths
  finding the plugins in a temporary `plugins.folders` folder, a startup scan finding them the same way when the engine
  starts, a plugin loading while the startup scan of a hanging file is still running, and safe mode skipping the startup
  scan. FST plugins are found in their own folders only, and other libraries there are passed over. For the blocklist: a plugin blocklisted for crashing twice is still on it after a restart and a scan, until it
  is reactivated; a scan takes only its own entry for a file off it; the startup scan leaves out an unchanged file that
  failed, but not one that changed, came from an older GNUbase or never got a plugin host, and `plugins.scan` and
  `plugins.reactivate` try it again. A project opened while the engine doesn't know its plugin gets it, with its
  parameter values, while the scan still waits for a hanging file, and also when the scan's last file and its end are
  applied together; a scan that the engine's end interrupts leaves the
  files it was done with in the cache; and the cache's plugins are known when the engine starts, until a scan finds
  their file changed, but not those of a file that is gone or outside the folders. Tests set the isolation switch so none scans the machine's installed plugins. A scan whose
  settings can't be written applies every file all the same and says in `warnings` what it couldn't save (#3311), also
  when a file comes in a call of its own long before the scan's end, as a file that hangs after it sees to; on Linux, a
  plugin file whose name isn't UTF-8 stays out of a scan of folders, and the others are found and saved.
- `tests/pluginmanager_ui_tests.cpp`: Studio > Plug-in Manager lists the effects, the search narrows them, a row's
  selection fills the information, Hide hides and shows the plugin; the collections pane makes a collection, adds the
  selected plugin, a folder and a separator, removes an entry, renames and deletes it, with the Default one left
  uneditable; drags of plugins, folders and separators into and inside a collection; sorting the Default collection and
  removing unavailable plugins; the report saved through the file dialog; the Blocklist tab lists a blocklisted plugin and Reactivate takes it off. With the test plugins loaded
  through the tests' plugin host (`test:gain`, `test:synth`): the Effects and Instruments tabs list them with their
  vendor, format and version, the information shows a running instance, and Hide hides the selected plugin; a click on
  a column head, a search and a reload from `plugins.changed` keep the selection on the same plugin; the collections
  pane chooses a collection, makes one with Add All Plug-ins and Copy Collection, adds plugins into selected folders
  and removes plugins from inside two folders at once; the display options list the plugins they name; Show Plug-in Information off and on, and a blocklisted test
  plugin moving to the Blocklist tab and back with Reactivate.
- `tests/inspector_tests.cpp`: the insert effect selector leaves out an effect hidden through `plugins.setHidden`
  while it is open, while a loaded slot keeps its name and panel; shown again, the selector lists it again.
- `tests/addtrack_tests.cpp`: the add track dialog's instrument choice leaves out an instrument hidden through
  `plugins.setHidden`, and lists it again once it is shown.
- `tests/mcptools_tests.cpp`: an MCP client lists the known plugins with `plugins.get` and inserts the built-in test
  effect it finds, and scans a test plugin file through `plugins.scan`, waiting for `plugins.scanned`; see
  [plugin-slots.md](plugin-slots.md).
- `tests/pluginhost_tests.cpp`: a plugin that fails twice in its host process is put on the blocklist with its reason
  (see [plugin-recovery.md](plugin-recovery.md)).
- `tests/coverage_tests.cpp` covers every command's MCP tool and Lua binding.
