# Performance data and benchmarks

Measuring the engine's load while it plays, the audio performance monitor, and benchmarks (#24).

- **Performance data** (#24): the audio engine times every block (`PerformanceMeter`). The load is the share of the block's duration spent processing it, averaged over about 0.3 s, with the peak block and the overloads (blocks above 1) since the last reset, and each processing thread's load from the time it spent on nodes. The audio thread publishes them through a triple buffer; `audio.performance` returns them with the disk streams' load (how far the stream furthest behind has run empty) and the playback dropouts since the last reset; `audio.get` has all of the session's as `playbackDropouts`. `audio.resetPerformance` starts a new measurement, like clicking the overload indicator in the performance monitor (#45), and tells every client with an event; a new device or new processing threads start over from nothing. A disk stream's load counts the blocks it still has to fill, so a new stream and one just located read as empty.
- **Performance monitor data** (#45, reference manual pp. 1589–1590): `audio.performance` has what the performance monitor shows. Real time is `load`, the peak is `peak`, the disk cache is `diskLoad` with `diskDropouts` for its overload indicator, and `blockSize` is the device's current block size (0 without a device). The processing overload counter `overloads` counts the blocks over their time plus `deviceOverloads`, the dropouts the driver reported: `Device::overloads()` counts the calls a backend makes to `reportOverload()`, from any thread, real-time safe. A block that ran late and that the driver also dropped counts twice. The dummy device reports one for every `audio.simulateOverload`. The dropout list with positions and related tracks waits for a later ticket.
- **Average, deadline and jitter** (#3335): `average` is the load of all blocks since the last reset together, while
  `load` follows the last 0.3 s. `deadline` is how long a block plays, which processing it may take. `jitter` is how far
  the time between the starts of two blocks is off that, averaged over about 0.3 s, and `maxJitter` the most since the
  last reset: a device that asks for its blocks irregularly leaves less time for some of them. The first block after a
  start has none before it. An offline render's blocks follow each other as fast as they can, which counts as jitter.
- **Load of what is processed ahead** (#3209, the manual's preprocessed load, p. 1589): `prefetchLoad` is the load of
  the threads of [anticipative processing](prefetch.md), which `load` leaves out: the share of their time that they
  spend processing, averaged over about 0.3 s, so at 1 they have no time left. `prefetchThreads` has each thread's,
  0 where nothing can run ahead, and is empty while the setting is off. Each thread adds up the time of the blocks it
  has processed (`PrefetchStream::work`), and the audio thread takes it after each of its own. A single chain runs on
  one thread at a time, so one that needs all of that thread's time shows as 1 / threads. `prefetchDropouts` counts the
  blocks of channels and busses that played silence since the last reset, as a thread was late with them; they aren't
  in `overloads`, as the device's block itself was on time.
- **Load over time** (#3335): `audio.performanceHistory` returns slices of about 0.05 s of blocks (or a longer block),
  each with its load, highest block, highest jitter and dropouts, and `prefetchLoad` and `prefetchDropouts` (#3209), so
  that a single late block still shows. The audio thread writes them into a ring of atomics that holds the last minute
  or more, as slices take whole blocks (`PerformanceHistory`), and readers leave out what is written over while they
  read. Slices are numbered on across
  resets and devices: a client passes the `next` of the last answer as `since` and gets only the new ones.
- **Load per plugin** (#3335): `plugin.performance` lists each plugin that processes audio, in the slots of channels and
  busses and as instruments, with its track, load and peak. `PluginSlot::process` measures them (`PluginLoad`) around the
  plugin's own processing, on whichever thread runs it. For a plugin in a host process that includes the wait for the
  process, so a slow host shows with its plugins. The peaks start over with `audio.resetPerformance`, a new device and
  new processing threads, as in `audio.performance`, and go on across `audio.reset`.
- **Audio performance monitor** (#3335, reference manual pp. 1589–1592): Studio > Audio Performance Monitor
  (`window.performanceMonitor`) opens or closes it, in a window of its own that workspaces keep
  (`resources/ui/performance-monitor.rml`, `ui::PerformanceMonitor`). The graph scrolls through the last 30 seconds of
  processing with the load, the peaks, the load of what is processed ahead and a vertical line for each dropout. Its top
  is 25%, 50%, 100%, 200% or 400%, the lowest that has room for the highest peak in view. Below are the numbers of
  `audio.performance`, the device's block size, sample rate and latencies and its timing source (the clock source, or
  the device's name if it has none to choose), and the plugins with their tracks, the highest load first. Dropouts,
  Processed Ahead (`prefetchLoad`) and Disk Cache light when something dropped out there; a click on one runs
  `audio.resetPerformance`, which can also have a key command of its own. The window asks for the graph ten times and
  for the numbers twice a second, only while it is open and never before the last answer is in.
- **Not yet:** the monitor's dropout list with positions, related tracks and suggestions, and values under the mouse in
  the graph.
- **Tests.** `tests/performance_tests.cpp` has the meter, the history with a reader on another thread, the plugin loads
  and the commands; `tests/performancemonitor_ui_tests.cpp` drives the window.
- **Driver dropouts and restarts** (#354, reference manual p. 1589): every backend reports its driver's dropouts to `reportOverload()`. ASIO: the driver's `kAsioOverload` message. WASAPI: a capture packet flagged as a data discontinuity, except the first after starting, which drivers may flag for the start. CoreAudio: the device's processor overload notification. JACK: the server's xrun callback. PipeWire: every increase of the xrun duration the graph's driver adds up in its clock (`spa_io_clock::xrun`, which ALSA's drivers keep; `XrunCounter`), ignoring the first cycle after starting and a switch to another driver's clock. The engine's own late blocks already count as blocks over their time. An `audio.reset`, which drivers ask for when their settings change or they lose sync, keeps the measurement (peak, overloads, cycles and the device dropouts so far); a reset that loses the device ends it. The manual counts a restart "due to the internal detection of excessive processing delay" as a dropout, not one after a settings change (#418), so the restart itself doesn't count: a backend whose driver asks for a reset because of a dropout reports that dropout with `reportOverload()` first. ASIO: a resync request; WASAPI: an endpoint that stops responding (the hang timeout), but not a WASAPI call that fails, as Windows also invalidates the stream when the endpoint is reconfigured, e.g. when its format changes in the sound settings (#431; `wasapiDropout`). Resets for a new buffer size, latency or sample rate (ASIO's other reset messages, CoreAudio's rate change, the device following the project's sample rate) count nothing. `audio.resetPerformance` reads the device's count once, so a dropout reported meanwhile is in either the measurement that ends or the new one.
- `gnubase-bench` (`tests/bench`) measures the engine by rendering instrument tracks offline: `workers` with 1, 2, 4 ... threads up to the hardware's, `tracks` with 8 to 128 tracks, `blockSizes` with blocks of 32 to 2048 frames, and `transposedEvents`, 16 and 64 audio events played as they are and following the project root key, each through a real-time stretcher of its own, with the speed of each and the megabytes each shifted event takes more, every render in a process of its own (the program starts its own file again with `--render-transposed` and numbers only, its files in a folder of the temp folder named by the run's process id, so that runs at once don't share them, removed also after a failed render; #1719, #1748), so that a render can't reuse memory that an earlier one freed ([transpose.md](transpose.md) has a measurement). CI runs it with `--quick` after the tests of every platform's Release build, without failing on its numbers, and keeps the JSON results as artifacts. These builds have no link-time optimization since #603, so the results from before its merge can't be compared with later ones: the series has a step there.
- `gnubase-bench --case pluginHosts` (#76) runs eight `test:gain` instances through the test plugin host in every
  hosting mode at 32, 64 and 128 frames, and inside its own process for comparison: deterministic IPC messages, block
  transfers and bytes copied, and the time and IPC overhead per instance and block. CI compares the overhead with its
  budget on the run's summary page (`tools/ipc-budget.sh`) and warns, but never fails, when it is over. The budget and
  the measurements are in [plugin-hosting.md](plugin-hosting.md#performance).
- Timing tests in Catch2 carry the `[benchmark]` label (#76): they report measurements for regressions without
  enforcing budgets, CI's test runs (including the sanitizer and LTO jobs, and macOS UI tests) and `tools/ci-local.sh`
  exclude them with `-LE benchmark`, and they run on demand with `ctest --preset <preset> -L benchmark`.

## The UI's frames (#3177)

`Shell::frameTimes()` keeps how long the last 600 frames took: the time since the frame before, and its work, split into input (events and their listeners), tasks (engine events and watched values), update (RmlUi's style and layout) and draw (with the wait for the display). MCP's `ui_frames` returns the median, the 95th percentile and the maximum of each. Measure in a Release build with a project of some size, on a machine that does nothing else: `ui_frames` with `clear`, a few seconds of playback, a drag or the like, then `ui_frames` again.

What costs time in RmlUi, and how the UI avoids it:

- **A layout is always the whole document's.** A new `width` or `height`, a new text, or a move of an absolutely positioned element with both `top` and `bottom` (or `left` and `right`) lays out everything in the window. What changes once a frame must not: a `<meter>` moves its bars with `top` instead of making them higher, the cursors have a `height` and not a `bottom`, and `widgets::showText` changes a text in place where it takes the space of the one before.
- **A new state styles the siblings, too.** When a class, a pseudo-class such as `:hover` or `:focus`, or an attribute changes, RmlUi matches the style rules again for the element, all its siblings and everything in them. So code sets an attribute only when its value changes, a `<splitter>` that is dragged covers the window so that the mouse hovers over nothing else, and a menu bar's menus hand the focus from one to the next in one go.
- **Hidden elements cost, too:** each is visited in every update and every layout. The mixer's strips therefore build the controls of a section when it is first shown (`Mixer::fillSections`): a strip has some 1200 elements with all its sections and about 100 with those shown by default.

SDL's GPU device runs with its debug mode, on Windows Direct3D's debug layer, only in Debug builds: it takes a third of a frame. The tests count layouts (`LayoutProbe` in `tests/widgets_tests.cpp`) and elements instead of measuring time.
