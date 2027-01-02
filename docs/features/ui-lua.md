# Lua in the UI

The UI has a Lua runtime of its own (#208): GNUbase's documents script themselves with it, and UI tests written in Lua
drive the UI with it. It is the same `scripting::Runtime` as headless scripts use ([Lua API reference](../api-reference.md)), so the UI's
Lua reaches the engine only through the engine API, like every other client.

- **Where it lives.** `app::AppUi` (`src/app/appui.h`) makes a trusted runtime (every standard library except
  `os.exit`) before RmlUi starts and closes it after RmlUi shut down, as RmlUi's Lua plugin needs. It runs on the UI
  thread; `print` writes to the app's standard output and the script console ([scripts.md](scripts.md)), which also
  runs the user's scripts on this runtime.
- **RmlUi's Lua plugin.** RmlUi's Lua bindings, built on GNUbase's Lua (compiled as C++, `RMLUI_LUA_BINDINGS_LIBRARY`
  `lua_as_cxx` in `CMakeLists.txt`), run on that runtime: a document's `<script>` runs when the document loads, and
  event attributes such as `onclick="..."` are Lua with `event`, `element` and `document`. Lua reads and changes the
  DOM, adds event listeners and opens data models (`context:OpenDataModel(name, table)`), through the global `rmlui`
  (`rmlui.contexts[1]` is the main window's context). Lua closes the data models it opens
  (`context:CloseDataModel(name)`), since the plugin frees a model only then. The plugin's own `print`, which writes
  into RmlUi's log, is replaced by GNUbase's again. Styling stays in RCSS: Lua sets classes and attributes, not style
  properties.
- **The engine.** `gnubase.<area>.<name>` sends a command and waits for its result, so a long command, such as a
  render, holds the UI until it is done. `gnubase.on` handlers get the engine's events in each step of the shell, and
  those that arrived meanwhile before a command or a function such as `gnubase.ui.translate` returns; a handler that
  fails is logged. Within a handler they wait until it is done: each event's handlers run to their end before those of
  the next event, so a handler never overwrites what a newer event showed. A step hands out the events that were there
  when it began, and the next one follows at once for the others: a handler whose own command causes its event again
  runs once a step, and the windows go on drawing. `gnubase.later(function)` runs a function in the next step of the
  shell, after the events that are waiting now are taken, so that a document writes what an event changed once the
  handler and its event are over: RmlUi sets the focus after a focus event's handlers have run
  (`Context::OnFocusChange`), and a document that replaced the element that click focused inside one of them leaves the
  focus on an element that is no longer there, which the next click reads. The articulation map setup writes its rows
  that way (`resources/ui/articulation-maps.rml`), and a script that doesn't run in the UI, which runs the functions,
  gets an error from `gnubase.later` instead of a function that would never run. So a command that a control sends from
  its `onchange` may rebuild the document with that control in it: the fork of RmlUi keeps elements whose
  parent's `inner_rml` is replaced during an event until the next update. `RemoveChild` destroys the element at once,
  so a handler has to replace `inner_rml` to remove the control whose event it handles. The one exception is a
  drop-down (`<select>`), which a handler of its change event may also remove with `RemoveChild` when the event comes
  from an option chosen with a click or a key, from its value set by code, or from closing its list without a choice.
  When the event comes from the drop-down's own update, which selects an option after the options changed, or from
  adding or removing an option, `RemoveChild` isn't safe. A handler that can't tell where the event comes from
  replaces `inner_rml`.
- **UI automation.** `gnubase.ui` has the MCP UI tools as functions (`app::addUiFunctions`, `src/app/uitools.h`):
  `ui_click` is `gnubase.ui.click`, with the tool's arguments as a table and its result as a table, a screenshot as the
  PNG file's bytes. Both come from one list of tools, and the arguments are checked against the same schemas, so Lua and
  MCP behave the same ([ui-automation.md](ui-automation.md), [mcp.md](../mcp.md#ui-tools)). The app adds
  `gnubase.ui.command`, which runs a key command as its keys would, by `command` and optional
  `parameters` ([key-commands.md](key-commands.md)), for documents' buttons such as the project window's Add Track
  (`gnubase.ui.command{command = "project.addTrack"}`). It runs in the window of the document that called it, so a
  dialog that a document in a window of its own opens shows in that window (#448): the nearest Lua local `document` up
  the caller's stack that is one of RmlUi's documents, as event handlers such as `onclick` and `onshow` have, names it
  (`scripting::Runtime::caller`). The walk stops at the call of a gnubase function, so Lua that one runs, such as the script console's prompt (`gnubase.ui.runLua`) or a script that `gnubase.ui.command` starts, doesn't see the console's `document`; without one, as in a script, it runs in the main window. It checks the command first, as `KeyCommands::check` does for
  keys, menu items and buttons (#669): a command that doesn't exist, parameters that aren't a table with keys (a list
  such as `{1, 2}`, or a string), parameters an engine command doesn't take or has of the wrong type, parameters for a
  UI command, and anything but `command` and `parameters` in its table raise a Lua error at the call, in users'
  scripts too, and nothing runs. The app also adds `gnubase.ui.openDialog`, which opens a `<dialog>` document
  (`resources/ui/<name>.rml`) over the calling document, as `AppUi::openDialog` shows its dialogs, with the table's
  other members as the document's attributes for its Lua, each a string, a number or a boolean:
  `gnubase.ui.openDialog{name = "cue-value.rml", mode = "sends", slot = "1", all = "false"}` opens the cue value
  dialog ([control-room.md](control-room.md)). The name is a file in resources/ui, not a path. The app also adds `gnubase.ui.formatTimecode` and
  `gnubase.ui.parseTimecode`, which the project setup dialog converts timecodes with
  ([project-setup.md](project-setup.md)), and `gnubase.ui.parseTime`, which the add track dialog reads a ruler track's
  time offset with ([ruler-tracks.md](ruler-tracks.md)), and `gnubase.ui.formatPosition` and
  `gnubase.ui.parsePosition`, which the Export Audio Mixdown dialog shows and reads its range with
  ([mixdown.md](mixdown.md)), and `gnubase.ui.projectSelection` and
  `gnubase.ui.selectInProject`, which read and set the project window's selection (`tracks` of the track list, `events`
  of the event display, and `markers`, which it selects when no events are given) for the project rule editor
  ([project-rules.md](project-rules.md)), and the first also the channels and busses selected in the mixers
  (`channels`), for the Export Audio Mixdown dialog ([mixdown.md](mixdown.md)), `gnubase.ui.selectAddedTracks`, with
  which the dialogs that add tracks select them ([track-list.md](track-list.md)), and `gnubase.ui.importMidi`, which the
  Import MIDI File dialog's Yes and No call with `newProject` to open the OS's file dialog for the MIDI file
  ([file-import.md](file-import.md)), and `gnubase.ui.openProject`, which opens a project file through the File menu's
  open path, asking about unsaved changes first ([project-files.md](project-files.md)) - the arranger editor's Open
  New Projects calls it with `path` after `arranger.flatten` wrote the new projects ([arranger.md](arranger.md)). On
  the UI thread the functions run at once;
  `gnubase.ui.wait` steps the shell between its checks. A step can't run inside a step (`Shell::step` throws), so
  waiting fails inside the UI's own event handlers, instead of handling events within one.
- **Side-chain sources.** `gnubase.ui.sideChainSources{project, slot}` returns `channels`, the ids of the audio channels
  that can be a side-chain source of the slot or hosted instrument, through `ui::routesTo`; the Side-Chain Routing panel
  offers these ([plugin-slots.md](plugin-slots.md#side-chain-sources-74)).
- **Lua UI tests.** Every `tests/lua/ui/*.lua` is a ctest test with the labels `ui` and `lua`. It runs in
  `test::UiApp`, the UI test harness ([ui-tests.md](ui-tests.md)), through the hidden Catch2 test case
  `[lua-ui]` (`tests/uiapp_tests.cpp`), which `GNUBASE_LUA_UI_TEST` tells which file, in the source folder. The file
  runs in the app's UI runtime: it loads documents with `rmlui`, drives them with `gnubase.ui`, checks the engine with
  `gnubase` and reports with `gnubase.test`, like the other Lua tests. Without an SDL_GPU device it is skipped, like
  the other UI tests. `tests/lua/ui/dialog.lua` opens a dialog by clicking, types a new name into a field bound to a
  data model, and checks that the dialog's Lua renamed the track in the engine. `tests/lua/ui/command.lua` runs a UI
  command and an engine command with its parameters through `gnubase.ui.command`, and checks that it refuses the
  calls above without running anything.
