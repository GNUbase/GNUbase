# Plugin recovery

A plugin never runs in GNUbase's own process (CLAUDE.md, rule 3), so a crash or a hang in one can't take the engine
down. A third-party plugin that stops working fails: it is bypassed, outputs silence and doesn't wait for its host
any more. The engine keeps running, reports the failure, offers to reload the plugin with the state it last saved of
it, and puts a plugin that keeps failing on the blocklist. `docs/architecture.md`, "Plugin hosting and IPC", describes
the deadlines and the watchdog that detect a crash, a hang or a broken protocol; this file describes what the engine
and the UI do about it.

## When a plugin fails

A plugin fails when its host process exits, when the host breaks the protocol, or when no block is answered for
`Deadlines::hang` (250 ms) after the first late block. A plugin that hangs marks its host hung: no new plugins go to
it, and its other plugins fail at their next block instead of each waiting for a deadline. The monitor tells a
crashed host (the process is gone) from a hung one (it still runs) and reports each failure once.

`plugin.failed` carries the `instance` the host manager created, the plugin `id`, its `name` and `path`, the host
`process`, the `reason` (`crashed`, `hung` or `protocol`), how often the plugin itself has failed and been counted since
GNUbase started or the plugin was reactivated (`repeat`, from 1, or 0 when only its host failed) and whether that put
it on the blocklist (`blocklisted`). A slot's plugin is silent for every block while it is failed; the audio of its
channel passes the slot unchanged.

## Reloading with the last saved state

`pluginhost.reload` takes the `instance` from `plugin.failed` and returns at once. The host manager creates the plugin
again on its job thread, in a new host process, and the proxy takes the instance over between two blocks, so the slot
keeps playing. `plugin.recovered` follows with the `instance` and plugin id when the plugin runs again, or
`plugin.reloadFailed` with the `error` when it can't be reloaded or activated; the plugin stays failed then. A reload
asked for while another job still uses the plugin waits for it, and one queued behind a reload that brought the plugin
back does nothing.

`RemotePlugin` keeps the bytes of the last state the engine knew of every remote plugin: the state a plugin was loaded
with, the state a move between host processes saved, and every state that `State::saveState` returned for a project or a
copy (`StateContext::Project` and `Duplicate`). A state saved for a preset isn't kept, as it may leave data out: an FST
plugin's holds only the current program. Reloading loads those bytes, so the plugin comes back where it was when the
state was saved, not at its defaults. Parameter changes made after that state was saved are dropped, also those that
only a preset has. If the engine never kept a state, the reloaded plugin gets all the parameter values the engine's
mirror last knew. They are flushed into the new instance before its first block; what its host doesn't take then goes
with the first blocks, as many per block as have room beside the block's own events. A reloaded plugin gets a reset with
its first block, so no note hangs.

A saved state can lack values that waited in the engine, were in a block not answered in time, or were flushed while
the plugin didn't process: a plugin may take flushed values over only with its next block, as VST3 processors do. The
proxy numbers every change of a value and notes the last change the plugin has processed audio with (the rule is at the
parameter mirror in `src/plugin/remote/proxy.h`). It keeps the values that a state may lack beside the state, as they
are once the state is saved, so none is older than the state's, and sends them again after a reload; a move between host
processes sends them to the new instance too. The saved bytes themselves, as a preset or a project gets them, still lack
what a VST3 plugin hasn't processed yet.

The proxy remembers the sample rate and block size the slot last asked for, also when that activation crashed or came
while the plugin was failed, and forgets them when the slot is deactivated. `RemotePlugin::reload` activates the new
instance for them itself, so a plugin that crashes again or refuses is reported with `plugin.reloadFailed`. If the
plugin wasn't active before, the proxy then asks the engine for a restart (`Host::requestRestart`): the slot takes over
the active plugin, or activates it anew if it wants another sample rate or other output ports by then, or if the plugin
refused to switch one of its outputs. A plugin whose slot is switched off is reloaded without being activated.

The state is the same one the plugin manager and the project's slots keep for a plugin; storing it in the project
file is #72. A plugin host process that is stuck in a plugin can't save a state itself, which is why the engine keeps
the last one it saved.

## Repeated failures and the blocklist

The host manager counts failures per plugin id, and only against the plugin that caused them. A hang counts for the
instance whose own block missed the deadline, and a protocol break for the instance that saw it; the other plugins of a
hung host fail too, so they can be reloaded, but they are not counted. A crash counts for a plugin only if its process
ran no other plugin's instances: a process that runs several plugins can't say which one crashed it, so its crash is
counted against none of them. One host process crash counts once however many instances of the plugin it had.

A plugin that is counted twice is added to the blocklist through `PluginManager::blocklist`: the id, the file and the
reason go into the `plugins.blocklist` user setting, and `plugins.changed` announces the entry. A blocklisted plugin
stays out of the Default collections and the plugin selectors, as if it were hidden, and the notice below offers no
reload for it. `plugins.reactivate` takes it off the list again (reference manual pp. 1005–1006), and the plugin scan
(#66) rescans it. The scan writes its entries through the same function, so there is only one way entries reach the
blocklist. A plugin blocklisted for failing while it ran stays so through restarts and scans.

The count is per plugin id for as long as GNUbase runs. Reloading a plugin does not reset it: a plugin that fails
again after a reload reaches the limit. A reload that fails itself, because the plugin crashes while it is created,
loads its state or is activated, is reported with `plugin.reloadFailed` and not counted. The count starts again when
GNUbase restarts, and when `plugins.reactivate` takes the plugin off the blocklist (`HostManager::resetFailures`): only
two more failures put it back. Reactivating a file that failed a scan resets the counts of that file's plugins too,
except those still on the list with an entry of their own. A failure that was counted before but not announced yet is
still reported, but no longer puts the plugin on the list.

## The notice in the project window

`ui::AppUi` listens to `plugin.failed` and opens `resources/ui/plugin-failed.rml` in the project window, naming the
plugins and why they stopped. Failures that arrive while the notice is open collect in it, so one crashed process that
ran several plugins gets one notice: Reload sends `pluginhost.reload` for every instance that isn't blocklisted.
Reload has no `result` attribute, so the notice stays open while the reloads run and a `plugin.reloadFailed` shows its
error in it; it reopens with the error if it was closed meanwhile. `plugin.recovered` drops that instance from the
list, and closes the notice once none is left. An instance that is gone when Reload is clicked leaves the list the same
way: its owner destroyed it meanwhile, such as the editor of an extension, which ends when its plugin crashes and starts
the plugin again when it is opened ([extensions.md](extensions.md)). If the engine refuses a reload for another reason,
the notice shows its error, as for `plugin.reloadFailed`. A blocklisted plugin's line says so and isn't reloaded. The
notice is the UI's only part in the recovery: it does everything through engine commands and events, like MCP and Lua
scripts do.

## Tests

- `tests/pluginhost_tests.cpp`: "a reloaded crash or hang plugin comes back with its last saved state" runs the crash
  and the hang test plugins in a host process, saves a state while their trigger is off, lets them crash or hang, and
  shows that the engine keeps running, that `pluginhost.reload` brings the plugin back with the saved state and that it
  processes again. "a state saved for a preset is not what a plugin is reloaded with" changes a value between saving for
  the project and for a preset, and gets the project's value back after a crash. "a plugin that failed while a job
  fetched its changes is reloaded once the job is done" holds that job while the host dies. "a plugin that fails twice
  is put on the blocklist" kills a host, reloads the plugin, kills the new host, and checks the repeat count, the
  `blocklisted` flag and the entry in `plugins.get`. "a reactivated plugin is blocklisted again only after two more
  failures" does so again after `plugins.reactivate`, for the plugin's entry and its file's, and "resetting a plugin's
  failure count covers failures nobody took yet" resets it while failures wait to be announced. "a crash of a host that
  runs several plugins is counted against none of them" and "a hang counts against the plugin that caused it, not the
  others of its host" put two plugins in one processor and check that only the culprit, if any, is counted.
- `tests/pluginslots_tests.cpp`: a plugin that crashes again or refuses in the reload's activation is reported as not
  reloaded and leaves no instance behind. At a sample rate it takes, it processes after the reload, the slot goes on with
  it without another activation, and with its slot off it stays off. Outputs switched on while it has failed play after
  the reload, and a plugin that failed while its slot processed is no failure any more once it is reloaded with the slot
  off. A plugin with 5000 parameters gets every value back. Values that wait for a late plugin survive its
  move, and a saved state with a reload. Values that a plugin's state lacks, because they were flushed or came with the
  plugin's stop, survive a move and a reload. A block's newer value stays when it overtakes a flush or the saving of a
  state, and a flushed one when a rescan read the older one. A move whose new instance holds its state load until the
  test lets it go fails after one job deadline, before a second one is over.
- `tests/pluginrecovery_ui_tests.cpp`: the project window shows the notice for a failed plugin, Reload sends
  `pluginhost.reload`, the plugin recovers in a new host process and the notice closes, with the engine still running.
  "a failed reload's error stays in the plugin notice" makes the reload fail and checks that the error shows in the
  open notice. "the plugin notice drops a plugin that is gone when it is reloaded" destroys the failed plugin before
  Reload is clicked and checks that the notice closes. "the plugin notice reloads every failed plugin of a crashed
  process at once" fails two co-hosted plugins and checks that one Reload brings both back.
- `tests/mcptools_tests.cpp`: an MCP client inserts the crash and hang test plugins into slots, sees `plugin.failed`
  with `crashed` or `hung` while GNUbase keeps running, and reloads each through `pluginhost.reload` with
  `plugin.recovered`; the crash plugin comes back with its saved state and processes again, while the hang plugin
  without a saved state fails again with the parameter values the engine last knew, is counted a second time and goes
  on `plugins.get`'s blocklist.
- `tests/pluginmanager_tests.cpp` and `tests/coverage_tests.cpp` cover the blocklist's setting and the new command's
  MCP tool and Lua binding.
