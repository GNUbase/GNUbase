# Plugin hosting

Third-party plugins never run in GNUbase's own process: they run in `gnubase-pluginhost` processes over shared-memory
IPC, as `docs/architecture.md` ("Plugin hosting and IPC") describes. There is no in-process mode.

## Hosting modes

How plugins are grouped into host processes is a user setting, `plugins.hostingMode`: `shared` puts every plugin in
one process, `perVendor` gives each vendor a process, `perPlugin` gives each plugin id a process shared by its
instances, and `perInstance` gives every instance its own. The default hosting mode is `perVendor`. A plugin can have a
mode of its own in `plugins.hostingOverrides`, an object by plugin id, e.g. `perInstance` to isolate an unstable plugin.
Both settings are restored when GNUbase starts, before any plugin loads. Plugins of another architecture, such as 32-bit
ones, run in processes of a plugin host for that architecture: [plugin-bridges.md](plugin-bridges.md).

`pluginhost.get` returns `mode`, `defaultMode`, `overrides`, `hosts` and `deactivated`. `pluginhost.setMode` changes
the mode, and `pluginhost.setOverride` sets or removes (with `null`) one plugin's override; both save the user setting
and return at once. Plugins whose process changes move on the plugin job thread with their state, between two blocks,
so they keep sounding the same; `pluginhost.changed` follows when the moves are done, with any plugin that could not
move in `errors`. Changing the settings with `settings.set` or `settings.reset` applies the same moves through
`Engine::applySettings`, so settings files, MCP and Lua scripts all reach the host manager.

## System messages on Windows

When a program loads a file that is no library, such as a damaged plugin file, Windows may show a message ("Bad Image")
that stays on top of all windows, and the load waits until somebody presses OK. Whether it does depends on the program's
error mode, which a process inherits from the one that starts it. A plugin host therefore turns these messages off when
it starts, before it loads a plugin (`platform::disableErrorDialogs`), in every use of `runPluginHost`: for plugins, for
a scan and in the tests' host. The load then fails at once, and the error reaches the engine as always. The host sets
the error mode of its process, which threads that plugins start follow, and that of its main thread, which loads the
plugins and keeps its own mode when a plugin changes the process's. Crashes are reported as before
([crash-reports.md](crash-reports.md)): `SEM_NOGPFAULTERRORBOX` stays as it was. Programs that a plugin starts inherit
the host's mode. The VST3 adapter converts the system's text about a failed load to UTF-8 (`moduleErrorToUtf8`), as the
SDK reports it in the ANSI code page. This concerns Windows only; macOS and Linux show no such messages.

## VST3 adapter

On Windows the adapter finds the binary in a VST3 bundle itself (`Contents/<architecture>/<bundle's name>`, with the
architecture folders in the SDK's order) and gives the SDK's module loader that file's path. The loader reads a single
file's path as UTF-8, but a bundle's in the ANSI code page, so bundles whose path has letters beyond ASCII would not
load. If Windows can't load the binary, the error names the binary's path. So does the error for a folder in the
binary's place, which the adapter doesn't give to the loader.

The VST3 adapter's host context (`HostApplication`) answers `IPlugInterfaceSupport`, which the component and the
controller get as the same context when the adapter initializes them. `isPlugInterfaceSupported` asks whether the host
uses a plug-in interface and returns `kResultTrue` for the interfaces the adapter queries and calls: `IComponent`,
`IAudioProcessor`, `IEditController`, `IConnectionPoint`, `IUnitInfo`, `IMidiMapping`, `IMidiMapping2`,
`IKeyswitchController`, `INoteExpressionController`, `IPlugView`, `IPlugViewContentScaleSupport` and
`IProcessContextRequirements`. It returns
`kResultFalse` for the rest, including `IMidiLearn` and `IAutomationState`, which are not
used.

When the component implements `IProcessContextRequirements`, the adapter asks it once after initialization and before
activation, and fills in only the process context fields the plug-in asks for: system time, continuous time, musical
position, bar position, cycle range, clock, tempo, time signature, chord, frame rate or transport state. The fields
GNUbase has no data for stay empty, and the always-valid sample rate and project time in samples are always set.
Fields the plug-in did not ask for keep their valid flags clear and are zero, even when the host knows their values. A
plug-in without the interface gets the full context, as older VST3 hosts gave.

A controller with `IMidiMapping2` (VST 3.8) is asked for its assignments through it instead of `IMidiMapping`: the MIDI
1.0 controllers fill the same map, and MIDI 2.0's registered and assignable controllers (by bank and index) change the
parameters the plug-in assigns to them, with their full 32-bit value. Relative controllers, assignments of the output
direction and `IMidiLearn2` are not used.

## Performance

`gnubase-bench --case pluginHosts` (#76) runs eight instances of `test:gain` through the test plugin host in every
hosting mode, over four vendor labels so the modes group them into 1, 4, 1 and 8 processes. It processes blocks of 32,
64 and 128 frames at 48 kHz on one audio thread, one instance after the other, and reports per instance and block the
deterministic IPC counts, the mean, median and 99th percentile of the time, and the IPC overhead: how much longer the
median block takes than with the same eight plugins inside the benchmark's own process, which GNUbase itself never
does.

### Budget

**The IPC overhead of an instance is at most 33.3 µs per block**, 5 % of a block of 32 frames at 48 kHz, so twenty
instances one after the other cost at most one such block. The overhead is the wake-up of the host's thread and back
and hardly depends on the block size, so the budget is the same for every size: 2.5 % of a block of 64 frames and
1.25 % of one of 128. It holds for every hosting mode, for a Release build on a desktop computer.

Two things track regressions:

- **The counts are enforced.** A test asserts the messages, block transfers and bytes per block exactly
  (`tests/pluginhostcounts_tests.cpp`), so a change that makes the audio path send more fails CI on every machine.
- **The times are reported, never enforced**, as shared CI runners vary too much to fail on numbers. After the tests
  of every platform's Release build, CI runs the benchmark, and `tools/ipc-budget.sh` writes its table to the run's
  summary page and one warning when a measurement is over the budget. A single warning can be a slow runner; warnings
  in run after run are a regression. The JSON is kept for 90 days in the artifact `benchmarks-<platform>`.

### Results

Each block of a hosted instance sends one `ProcessInfo` and one `Transport` message and receives one `Result` message
(three messages in all), with one block transfer in each direction. The engine copies the input samples into the
shared-memory slot and copies the output samples back out. For the benchmark's stereo `test:gain` instance that is 3
messages, 2 block transfers and 624, 1136 or 2160 bytes copied per block at 32, 64 and 128 frames (message payloads
plus two stereo channels each way at 4 bytes per sample). Every active instance has an audio connection of its own, so
these counts are the same in every hosting mode; grouping changes only how many processes carry them. A test asserts
them exactly (`tests/pluginhostcounts_tests.cpp`).

| Hosting mode | Processes | Messages | Block transfers | Bytes copied (32 / 64 / 128 frames) |
|---|---|---|---|---|
| `shared` | 1 | 3 | 2 | 624 / 1136 / 2160 |
| `perVendor` | 4 | 3 | 2 | 624 / 1136 / 2160 |
| `perPlugin` | 1 | 3 | 2 | 624 / 1136 / 2160 |
| `perInstance` | 8 | 3 | 2 | 624 / 1136 / 2160 |

IPC overhead in µs per instance and block, with the share of the block it takes. Release build, a 16-core desktop
processor with other work running, Windows 11, median of seven runs:

| Hosting mode | Processes | 32 frames | 64 frames | 128 frames |
|---|---|---|---|---|
| `shared` | 1 | 17.9 (2.7 %) | 18.0 (1.4 %) | 18.1 (0.7 %) |
| `perVendor` | 4 | 15.8 (2.4 %) | 16.2 (1.2 %) | 16.5 (0.6 %) |
| `perPlugin` | 1 | 16.7 (2.5 %) | 15.1 (1.1 %) | 14.1 (0.5 %) |
| `perInstance` | 8 | 15.8 (2.4 %) | 15.1 (1.1 %) | 14.7 (0.6 %) |

Inside one process the same plugin takes 0.3 to 0.6 µs, so nearly all of the time is IPC. The runs ranged from 9.7 to
21.5 µs, more than the modes differ, and the 99th percentile was 29 to 49 µs, far below the 2 ms after which a block
is late at the earliest. On CI's shared runners the whole time per instance and block, the plugin included, was about
16 µs on Linux and 27 µs on Windows (median of ten runs, which ranged from 7 to 45 and from 16 to 58 µs).

All modes stay within the budget, so there is no asynchronous mode that would hand blocks over one cycle late: a block
is answered within the same cycle. The deadlines for late blocks stay as they are, too.

## CLAP adapter

The CLAP adapter (`src/pluginhost/clap`, #67) maps CLAP plugins onto the plugin API ([plugin-api.md](../plugin-api.md));
[clap-adapter.md](clap-adapter.md) has the full mapping, including that of `clap.gui` to the `Gui` and `HostGui`
extensions, and [plugin-editor-windows.md](plugin-editor-windows.md) the windows the editors open in.

## LV2 adapter

The LV2 adapter (`src/pluginhost/lv2`, #149) runs LV2 plugins on Linux; [lv2-adapter.md](lv2-adapter.md) has the mapping.

## FST adapter

The FST adapter (`src/pluginhost/fst`, #150) runs VST2-compatible plugins; [fst-adapter.md](fst-adapter.md) has the
mapping.

## Audio Unit adapter

The Audio Unit adapter (`src/pluginhost/au`, #148) runs version 2 Audio Units on macOS; [au-adapter.md](au-adapter.md)
has the mapping.

## Default hosting mode

The default hosting mode is `perVendor`. The deterministic counts are identical in every mode, so they give no reason
to choose another one, and the overhead differs less between the modes than between two runs, so none is worth its
extra memory (`perInstance`) or a crash that takes every plugin down (`shared`). One process per vendor keeps a crash
to one vendor's plugins while the number of processes stays small.

## What a host process may report (#3277)

A host process is not trusted: what it says about a plugin comes from the plugin, and a host that went wrong sends
anything. The engine sizes memory by two of those numbers, so `read(Reader&, PluginInfo&)`
(`src/plugin/remote/protocol.cpp`), through which every plugin info from a host process comes, refuses an info that has

- a port with more than 256 channels, or more than 256 channels in the ports of one direction together
  (`g_maxPluginChannels`): an audio connection has room for no more. The counts are added in 64 bits (`channelsOf`),
  so counts that wrap around in 32 bits don't pass as few. The host process adds them the same way before it takes an
  audio connection (`PluginStub::activate`), and the proxy's loops that copy a block's channels stop at the
  connection's `maxChannels` whatever the ports say.
- a latency above `g_maxPluginLatency` (`src/plugin/extensions.h`): 2^23 samples, just under three minutes at 48 kHz
  and 44 seconds at 192 kHz, far beyond the longest look-ahead and linear-phase plugins. The slot's ring for the
  delayed input and the graph's delay lines are sized by the latency; at the limit a slot's ring takes about 840 MB.

A tail is a time and never a size, so every number is one.

A refused info fails what asked for it, with a warning in the log that names the plugin and the number: the plugin is
not made, or not activated, and is listed among the plugins that couldn't be loaded
([plugin-slots.md](plugin-slots.md#plugins-that-couldnt-be-loaded)). The latency is not cut down to the limit instead:
the plugin would play, but out of line with everything else and with the largest ring there is, and nobody would see
why. An instance that the host activated with such an info is deactivated there again, so it activates once it reports
a latency that a plugin can have. `PluginSlot::activate` checks the latency once more for plugins that reach it another
way, and computes its ring's length in `size_t`.

In the graph, a path's latency is its processors' latencies added in 64 bits and no more than `g_maxPathLatency`
(2^30 samples, `src/engine/graph/graph.h`), so that many large latencies in a row never wrap around to a small one.

## Tests

- What a host process may report (#3277): `tests/pluginhost_tests.cpp` writes plugin infos with latencies up to and
  above the limit, with every kind of tail, and with ports whose channel counts are too many or wrap around in 32 bits,
  and checks which `read` takes. `tests/pluginslots_tests.cpp` checks that a slot doesn't activate a plugin with such a
  latency, plays nothing meanwhile and activates it once it reports less, in process and through the test plugin host
  (`test:reportedlatency`), and that the test format's `test:wrapports` isn't made and `test:wrapactiveports`, whose
  counts wrap around only once it is active, isn't activated, with their host process still running.
  `tests/graph_tests.cpp` ("path latencies stop at the limit instead of wrapping around") adds up six latencies that
  wrap around in 32 bits.
- `tests/clap_plugin_tests.cpp` ("the CLAP test plugins' fake editor reports sizes and asks the host to resize and
  close"): loads the CLAP test plugins through `clap_entry` and checks the fake `clap.gui` editor's APIs, sizes,
  resizing, window handles and host requests.
- `tests/clap_adapter_tests.cpp` ("a CLAP plugin's editor passes the adapter and its requests reach the host", "a CLAP
  test plugin's editor passes through a host process in every hosting mode"): checks the adapter's `Gui` mapping and
  floating-only creation, sizes, that floating editors are not resized by the host, transient handles, that destroying
  a plugin destroys its open editor first, and that `clap_host_gui` requests reach the host or are deferred from other
  threads, and checks the test plugin's editor through the proxy in every hosting mode.
- `tests/pluginhost_tests.cpp`: "switching the hosting mode keeps every plugin's state and sound" renders plugins in
  host processes and switches modes and overrides, comparing every plugin's output and state each time; "the hosting
  mode and overrides are user settings restored at startup" sets them through `pluginhost.setMode`,
  `pluginhost.setOverride` and `settings.set`, restarts the engine and checks the restored mode and overrides; "the
  hosting mode is set through engine commands, and the moves are reported" covers the commands and the
  `pluginhost.changed` event; "the plugin host benchmark runs every hosting mode at every block size" runs
  `gnubase-bench --quick --case pluginHosts` and checks the modes' host process counts, that every measurement is a
  positive number, and that the overhead and the budget's verdict follow from the times, whatever these are.
- `tests/pluginhostdialogs_tests.cpp` (Windows only): a scan of a file that is no library, once as `.clap` and once as
  `.vst3`, in a host started with the error mode 0 fails with the host's error and shows no system message; and a thread
  that turned the messages off loads such a file without one after the process's error mode was set back to 0. The
  programs run as copies with a name of their own, so that their messages can be found, and closed when a test fails.
- `tests/pluginhostcounts_tests.cpp`: "a hosted plugin carries fixed IPC counts per block in every hosting mode" asserts
  the messages, block transfers and bytes copied per block and instance in every hosting mode.
- `tests/settings_tests.cpp`: "the default hosting mode equals the documented one" checks that the default in the
  engine, in the user setting and in this document is the same.
- `tests/hostmenu_tests.cpp`: GNUbase's parameter menu entries and the actions that Add "x" to Quick Controls and to
  quick control 3, read and write automation and the Remote Control Editor run, in every hosting mode; popups with and
  without the plugin's own entries, choices, refused choices and a popup that isn't open, and closing on editor close
  and plugin failure. `test:hostmenu` in the test format asks for the menu.
- `tests/pluginhost_tests.cpp` ("remote controls pass through a host process in every hosting mode"): compares a
  plugin's remote control pages in process and through a host process in every hosting mode, and reads them from the
  proxy's cache after the host process is gone.
- `tests/pluginhost_tests.cpp` ("the gui extension reaches a plugin in every hosting mode", "plugin.openEditor,
  plugin.resizeEditor and plugin.closeEditor drive an editor in every hosting mode", "plugin editors follow their slot's
  plugin in every hosting mode", "a plugin's editor requests resize, show, hide and close its editor", "a checked plugin
  checks the gui extension"): compares every `Gui` call in process and through the test plugin host in every hosting
  mode, drives the test format's fake editor with `plugin.openEditor`, `plugin.resizeEditor` and `plugin.closeEditor`
  and checks their events, checks that opening again after a resize answers the resized size and that resizing a
  closed editor fails, checks that a host crash along with removal, replacement and reload closes an open editor once,
  checks that a host crash while an editor is open leaves GNUbase running, and checks that a plugin's `HostGui`
  requests update the editor's tracked size and shown state and announce their events.
- `tests/pluginhost_tests.cpp` ("low-latency mode passes through a host process in every hosting mode"): compares
  the low-latency mode in process and through a host process in every hosting mode, checks that it moves with a
  plugin to another host process, and checks the `CheckedPlugin` rules.
- `tests/pluginhost_tests.cpp` ("the remote proxy covers every plugin extension id of the API"): checks that every
  plugin extension in the plugin API is present in process and through the proxy.
- `tests/instrumenthosting_tests.cpp` renders an instrument track in every hosting mode through the test plugin host.
- `tests/vst3_adapter_tests.cpp` ("a VST3 plugin asks its host context which plugin interfaces are supported" and its
  plugin host process variant): checks that the adapter test plugin's host context answers `IPlugInterfaceSupport` with
  `kResultTrue` for `IMidiMapping`, `IMidiMapping2`, `IPlugView` and `IPlugViewContentScaleSupport` and `kResultFalse`
  for `IMidiLearn`, in process and through a host process.
- `tests/vst3_adapter_tests.cpp` ("the VST3 adapter fills only the process context fields the plug-in asks for"): checks
  the requested tempo, transport state and musical position in the process context, and that the continuous time, bar
  position, time signature and cycle range the adapter test plugin does not ask for stay empty.
- `tests/vst3_adapter_tests.cpp` ("MIDI 2.0's registered and assignable controllers reach a VST3 plugin through
  IMidiMapping2"): checks the assigned controllers, that other kinds, banks, indices and channels change nothing, and
  that the MIDI 1.0 assignments of `IMidiMapping2` replace those of `IMidiMapping`.
- `tests/coverage_tests.cpp` covers the commands' MCP tools and Lua bindings.

## VST3 channel context

When the controller implements `ChannelContext::IInfoListener`, the VST3 adapter calls `setChannelContextInfos` after
the controller initializes and again whenever the host reports a track info change through `TrackInfoListener`. The
attribute list carries the channel's name and its length (`kChannelNameKey`, `kChannelNameLengthKey`) and its color
(`kChannelColorKey`, an ARGB value with full alpha), all read from the host's `HostTrackInfo` extension. The index is
not sent: the wrapper's `TrackInfo` has no channel index, so `kChannelIndexKey` is absent. The adapter offers
`TrackInfoListener` only for such a controller; a controller without `IInfoListener` gets no calls.

The tests in `tests/vst3_adapter_tests.cpp` ("a VST3 plugin's channel context reaches its controller after init and on
changes", "a VST3 plugin without IInfoListener is unaffected by the host's channel context" and the plugin host process
variant) cover the values after initialization and after a change, and check that a plugin without the interface is
unaffected.

## VST3 editor

The controller's view (`IPlugView`) is the adapter's `Gui` extension (`src/pluginhost/vst3/editor.h`). VST3 editors are
embedded, so `guiIsApiSupported` refuses floating ones, and `guiShow` succeeds only once `guiSetParent` has attached the
view to a window of the host process. That window is the plug-in's frame
([plugin-editor-windows.md](plugin-editor-windows.md)), and the frame follows the view's size, resizing, hiding,
showing and closing.

- **Window kinds:** `HWND`, `NSView`, `X11EmbedWindowID` and, on Linux, `WaylandSurfaceID`, as far as the view supports
  them. For Wayland the host application makes an `IWaylandHost`, and the view's frame is an `IWaylandFrame`
  (`src/pluginhost/vst3/wayland.h`, [plugin-editor-windows.md](plugin-editor-windows.md#wayland)).
- **One view:** the first question about the window kinds creates the view, and `guiCreate` uses the same one. Loading a
  plugin creates none, so every plugin with a controller offers `Gui`; one without a view supports no window kind.
- **Size:** `guiCanResize`, `guiAdjustSize` and `guiSetSize` are the view's `canResize`, `checkSizeConstraint` and
  `onSize`. When the view asks its frame for another size (`IPlugFrame::resizeView`), the request goes to
  `HostGui::guiRequestResize`, and if the host accepts it the view gets `onSize` in the same call, as VST3 requires,
  unless the host has set a size itself. Only a request for the size the host knows already, the one it last read, set
  or accepted, doesn't reach it. The view's own size doesn't count, as many views resize their content before they ask.
  A request from another thread, or while the view is taking a size it asked for, is refused.
- **Scale:** `guiSetScale` goes to `IPlugViewContentScaleSupport`, except on macOS, which scales views itself.
- **Run loop:** on Linux the frame is also VST3's `IRunLoop`: the editor's timers and file descriptor watches become the
  host process's (`HostTimers`, `HostFileDescriptors`). What an editor leaves registered goes when it closes.
- **Closing** takes the view out of its window before it loses its frame, and destroying the plugin closes an open editor
  before the controller terminates.

Forwarding the keys an editor didn't handle (`IPlugView::onKeyDown`) and `IComponentHandler2::requestOpenEditor` are not
done yet.

The tests in `tests/vst3_editor_tests.cpp` drive the adapter test plugin's view, which opens no window and logs its
calls: creating, attaching, sizing, scaling and closing in process and through a host process, accepted and refused size
requests, also from a view that has resized itself already, from another thread and from within `onSize`, a view that
takes longer to create and attach than the deadline of quick calls, and the run loop's timers and watches. On Windows, a
test opens the view in its host process's frame: its size, the view's resize request that resizes the frame, hiding and
showing, and closing that destroys the frame.

## VST3 context menu

The adapter's component handler implements `IComponentHandler3`. A controller that queries it creates a context menu
with `createContextMenu`; the returned `IContextMenu` holds GNUbase's entries for the parameter (or for the whole
plugin, when the parameter id is null) from the host's `HostContextMenu` extension. Entries, check marks, disabled
entries, separators and submenus map to VST3's item flags, and each entry's target runs the host's action for the
parameter. `popup` asks GNUbase to show its own menu at the click (`hostContextMenuCanPopup`, `hostContextMenuPopup`),
as the host's menu in [plugin-api.md](../plugin-api.md) covers. A plugin adds, reads and removes its own entries through
the menu with its own target. While the menu holds plugin entries, `popup` goes to the host's `HostMenuPopup`, which
shows them below GNUbase's own; the entries' actions are indices into the targets, since two targets may use the same
tag. An entry without a target is shown disabled, and unpaired surrogates in a label become question marks. The labels
of GNUbase's own entries are cut after a whole character to the 127 UTF-16 units that VST3's strings have room for, with
a question mark for each invalid byte.
`src/pluginhost/popupitems.h`, shared with the CLAP adapter, prepares the entries for the host: a group end without a
start is left out, a group left open is closed, and the menu is cut at 1024 items.

`popup` returns before the user has chosen. This deviates from the SDK's example on purpose, whose comment expects the
call to wait for the user: waiting would block the main thread of the host process and every plugin in it. The component
handler therefore holds the targets, which outlive the menu that the plugin releases right after `popup`, until the
popup closes, a new one replaces it (also one without plugin entries) or the plugin terminates. When the user chose one
of the plugin's entries, its target runs with its tag (`MenuPopup::hostMenuClosed`).

The SDK allows `executeMenuItem` only while the plugin's view exists. The adapter's `Editor` therefore drops the targets
(`ComponentHandler::dropMenu`) before it removes the view, when the editor closes or moves to another window, and a
later choice is ignored.

On a host without `HostMenuPopup`, `popup` fails while the menu holds plugin entries, so the plugin can read the host's
entries with `getItem` and show a menu of its own. Calls off the adapter's main thread fail, and a host without
`HostContextMenu` gives the plugin no menu (null from `createContextMenu`).

In a plugin host process, all of this goes to the engine as questions on the control connection
([plugin-api.md](../plugin-api.md), "The host's menus across processes").

The tests in `tests/vst3_contextmenu_tests.cpp` cover the item mapping, actions, popups with and without plugin entries,
labels, limits, the targets' lifetime, failures and the main-thread refusals on the component handler, and through the
adapter test plugin and its parameter trigger the way to the host and back, also when the editor closes meanwhile, in
process and in every hosting mode, there also with an engine that doesn't answer and a host process that dies while the
menu is open.

## Plugin host menus

The engine's plugin slots answer `HostContextMenu` and `HostMenuPopup` ([plugin-api.md](../plugin-api.md), "The host's
menus across processes"), in process and through plugin host processes. GNUbase's entries for a parameter are Read
Automation and Write Automation (check entries, which add the parameter's lane when it has none), the Remote Control
Editor, and Add "x" to Quick Controls next to Add "x" to Quick Controls Slot with its eight slots; for the whole plugin,
Remote Control Editor alone. A plugin's own entries follow them in a popup.

The engine announces `plugin.hostMenu` with the slot, the popup's id, the parameter, the click in the editor's pixels
and the entries: kind, label, action, enabled, checked and whether the entry is the plugin's own; GNUbase's entries also
carry the UI's string id and arguments. `plugin.hostMenuClosed` follows with whether one of the plugin's entries was
chosen and its action. `plugin.hostMenuChoose` runs one of GNUbase's entries or tells the plugin of its choice;
`plugin.hostMenuClose` dismisses the popup; `plugin.hostMenuAction` runs one of GNUbase's entries for a plugin that
shows GNUbase's menu itself (`HostContextMenu::performHostContextMenuAction`). Closing the editor, a failed, replaced
or removed plugin, and a new popup close the open one. The UI shows the menu in a window of its own at the click, over
the editor's frame (`resources/ui/plugin-host-menu.rml`), with GNUbase's entries from the string table and the plugin's
labels as user data; `tests/inserts_ui_tests.cpp` checks it on Windows, also in pseudo mode.
