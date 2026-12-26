# FST adapter

The plugin host's FST adapter (#150, `src/pluginhost/fst`) runs VST2-compatible plugins. It is the only code that talks
to them, through the header of [FST](https://git.iem.at/zmoelnig/FST) (`ext/fst`), a free description of their interface
made without the original SDK. It adapts them to the GNUbase plugin API ([plugin-api.md](../plugin-api.md)).

## Loading

- The format `fst` (`makeFstFormat()`, in `builtinFormats()`) loads a `.dll` on Windows, a `.so` on Linux and a `.vst`
  bundle on macOS (the executable in `Contents/MacOS` that `Info.plist` names, else the one named as the bundle), and
  looks for its entry point, `VSTPluginMain`. Other libraries have these extensions too, so one without the entry point
  is a file without plugins, not an error. The plugin scan therefore looks for FST plugins only in folders of their own
  ([plugin-manager.md](plugin-manager.md#the-plugin-scan)).
- A plugin's id is `fst:` and its unique id as an unsigned decimal number, which is also the device id in DAWproject
  files, as DAWproject requires.
- Only an instance can tell a plugin's name, vendor and kind, so listing a file's plugins makes one. A **shell**, a file
  with several plugins, lists their ids, and makes the one whose id the host answers when it asks for it
  (`audioMasterCurrentId`).
- A plugin that can't replace its output (`effFlagsCanReplacing`, an older way to process) is refused.
- `makeFstFactory()` takes an entry point that is already in memory; the tests use it for a recording plugin.

## What is mapped

- **Audio ports:** the interface only has numbered inputs and outputs, so each two are a stereo port, and one left over
  is a mono port. The first ones are the main ports, further inputs are side-chain inputs (all of an instrument's are),
  further outputs are auxiliary outputs.
- **Parameters** have the values 0 to 1, their index as their id, the label as the unit, and as the default the value the
  plugin starts with. A plugin that says for none of its parameters that it can be automated doesn't know the question:
  then all can be. The plugin gives a text only for the value a parameter has now, so `paramValueToText` answers for no
  other. For `paramTextToValue` the plugin has to set the parameter; the adapter reads the value and sets it back.
- **Sub-blocks:** parameters change without a sample offset. A block is split where they change, on a grid of 32 frames
  (`g_minParameterSubBlock`) from the last change of the transport, and where the transport changes. A change takes effect
  at the grid position before it, and no piece is shorter than 32 frames unless the transport's changes are closer.
- **Transport:** `audioMasterGetTime` answers with the sub-block's time on the audio thread. Other threads get a time
  without valid fields but the sample rate.
- **Notes and MIDI:** a plugin that is an instrument or says that it takes events has a note input for MIDI 1.0, or MPE
  if it answers yes to `MPE`; `NoteConverter` turns the notes into messages ([clap-adapter.md](clap-adapter.md) has the
  table). Notes the plugin sends come back as note events, other messages as MIDI. MIDI 2.0's articulation attributes
  (#1862) have no place in the interface; the key switches of an articulation map reach the plugin as notes.
- **Reset** sends all notes off and all sound off on every channel before the next block's events. Switching the plugin
  off and on, which would clear its delay lines too, is only allowed on the main thread.
- **State:** the plugin's own data (a chunk) if it has such: for projects and copies an `.fxb` file with the bank, all
  its programs, and which one is selected; for presets an `.fxp` file with the current program. The selected program is
  set before the bank, so that choosing it can't undo what the bank restores. A plugin without chunks has an `.fxp` file
  with the values of its parameters. Loading takes all of them in every context and refuses another plugin's file.
- **Presets:** the plugin's programs, if it has more than one, and `.fxp` and `.fxb` files by their path.
- **Latency and tail** are read when the plugin is activated. A new latency or new inputs and outputs restart it.
- **Edits:** the gestures and values of the plugin's editor go to the engine with the next block or parameter flush.
  What the plugin reports while GNUbase sets a parameter is an echo and is left out.
- **Editors** are embedded views (Win32, Cocoa, X11), in the window that the host process makes for them
  ([plugin-editor-windows.md](plugin-editor-windows.md)). Their size is fixed, except that the plugin can ask for another
  one. The host process calls `effEditIdle` every 20 ms while the editor is open.
- **Host calls** that the wrapper allows only on the main thread wait for the next `onMainThread`.

## Not yet

The other programs of a plugin without chunks (its state has only the current one's values, and loading puts them into
the program that is selected), speaker arrangements (surround plugins get stereo ports), keys that the editor doesn't
handle, banks of parameter values (`FxBk` files), 64-bit processing, and the switch that turns the format off (Enable
VST 2 Plug-ins, reference manual p. 1002) with the window's list of the folders (p. 1003). 32-bit plugins run in a
bridge ([plugin-bridges.md](plugin-bridges.md)), but the scan doesn't look into the 32-bit programs' folders by itself:
they have to be in `plugins.fstFolders`.

## Tests

`tests/fst_adapter_tests.cpp` loads the FST test plugins ([tests/plugins](../../tests/plugins/README.md)) through the
adapter: their description, a library that is no plugin, audio with a parameter change, notes at their sample offset,
gestures, no allocations while processing, a renamed bundle, and the state blob's round trip through a plugin host
process and a preset file. A recording plugin shows the lifecycle, names in both encodings, ports, programs, a bank with
edits in several of them, the sub-blocks and their transport, notes, MIDI and system exclusive messages in both
directions, MPE, a reset, what the plugin asks of its host on every thread, the restart for a new latency and new
outputs, the editor, and a shell. The preset files are checked byte by byte, also cut off at every length.
`tests/pluginscan_tests.cpp` checks the folders and the scan, and `tests/pluginstates_tests.cpp` that a scanned plugin
keeps its state in a saved project, also when only `project.xml` tells which plugin it is.
