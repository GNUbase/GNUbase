# Key commands

Keys run commands (#57, reference manual pp. 1554–1574): the engine's commands and the UI's own, by a default key map
written once for every platform, depending on where the focus is. The code is in `src/ui/keycommands.h`; the app sets
it up in `app::AppUi`.

- **Commands.** A key command is an engine command, by its name (`transport.toggle`) with the parameters its binding
  gives it, or a command of the UI's own (`ui::UiCommand`, added with `KeyCommands::add`), such as zooming or opening a
  window. Both share the engine's ids, "area.action"; a UI command can't take an engine command's id. Engine commands
  go through the UI's engine client (`EngineBinding::send`), so a key can do nothing that MCP and Lua can't, and
  `engine.commandLog` shows what a key did as sent by `ui`. A failed command is logged. While an action before it
  waits for an answer, such as Delete for the zero crossings of a range just drawn, an engine command waits with it
  (`EngineBinding::afterAwaited`, [ui-engine-binding.md](ui-engine-binding.md)), so the two go in the order pressed.
  The event display's actions wait the same way; the UI commands of other views, such as the track list's
  `track.duplicateSelected`, run at once (#1179): in a macro or a script, one of them right after Delete on a range just
  drawn can run before the delete.
- **Key map.** A binding (`ui::KeyBinding`) has keys, a command, the command's parameters and a focus zone (none for
  everywhere). `bind` checks the keys, and the command and its parameters with `check` (#446), which menu items and
  transport controls use too: the command must exist, an engine command's parameters must fit its schema, and a UI
  command, which takes no parameters, gets an empty object; it throws `std::invalid_argument` naming the command.
  Keys bound again in the same zone replace what they did there. A command may have several keys, as in the reference
  ("Assign Additional Key"). `keysFor(command, parameters)` returns the keys bound to a command as the platform writes
  them, in the order they were bound, for menus (#54) and tooltips; `run` runs a command as a key would, for a menu
  item. `enableWhen(command, enabled)` says when a command can run and `canRun` asks, so that the main menu disables
  its items ([main-menu.md](main-menu.md)); keys run their commands either way.
- **Tooltips.** The tooltip of a control that runs a command shows the keys bound to it at the end of the label, in
  parentheses as `ui::keyName` writes them and as menu items show them, with all keys separated by ", ", e.g.
  "Object Selection (1)" or "Snap On/Off (J)"; a command without a key ends in the exclamation mark of the reference
  manual (p. 1554), e.g. "Comp!". The element's `title` attribute stays its label from the string table: the tooltip
  adds the suffix as it shows and updates while shown when the user's key commands or macros change
  (`KeyCommands::tooltipText`). Controls whose command the UI knows are the transport bar and panel commands and
  their editable positions, tempo and signature, the project window's tools, nudge, snap, auto-scroll, zone toggles and
  other command buttons, the track controls Edit In-Place and Activate Tempo Track, and the editor toolbars' nudge,
  snap, transpose and quantize buttons whose clicks run a key command (not the list editor's own nudges).
- **Writing keys.** `ui::parseKeys` reads `Space`, `Mod+Z`, `Shift+Alt+F5` or `Ctrl+Num+`, in any case: letters,
  digits, F1 to F24, the named keys (Enter, Escape, Tab, Backspace, Delete, Insert, Home, End, PageUp, PageDown, the
  arrows Up, Down, Left, Right, Space), the punctuation keys `. , - +`, `Alt` on its own (with Alt held, as the
  keyboard sends it, so that MCP's `ui_key` can press it to open the menu bar, [main-menu.md](main-menu.md)), and the
  keypad's own keys Num0 to Num9, NumEnter, `Num*`, `Num/`, `Num+`, `Num-` and `Num.`, which the reference uses for
  the transport. `Alt` on its own can be read but not bound (`KeyCommands::bind` throws, and the user's key commands
  leave out an entry with it): Alt pressed and released alone opens the menu bar ([widgets.md](widgets.md)), so a
  command on it would run with the key down and toggle the menu bar with the key up. Alt with another modifier or key
  is fine; the Right Alt key is written Alt too. Letters and punctuation follow the keyboard layout (SDL's key codes);
  digits are digits on French layouts too.
- **Per platform.** `Mod` is the platform's command key: Cmd on macOS, Ctrl on Windows and Linux, the reference's
  "Ctrl/Cmd". `Ctrl` is the Control key everywhere, for the reference's few bindings with a real Ctrl on macOS; `Alt`
  is Option on macOS, `Meta` (or `Cmd`) the Command, Windows or Super key. `ui::keyName` writes keys as the platform
  does, modifiers in the order Ctrl, Alt, Shift, Cmd: `Ctrl+Shift+Z` on Windows and Linux, `Shift+Cmd+Z` on macOS
  (`Opt` for Alt). The default key map is written with `Mod`, so it is the same on every platform.
- **Elements first.** RmlUi gets every key first, at the focused element, from where it bubbles up. An element that
  uses a key stops its propagation: a text field keeps the keys typed into it, and also the arrow keys without
  modifiers that it can't use at its first or last line or character, which RmlUi lets through to move the focus
  (`nav`): where they move it nowhere, `KeyCommands::press` runs no command for them. A focused button is clicked by
  Space and Enter (only in dialogs and setup panes, [widgets.md](widgets.md)), a focused knob, fader or slider turns
  with the arrow keys, menus and dialogs keep their keys, Tab moves the focus: between the zones of a docking window
  (the key commands `focus.next` and `focus.previous`, which the docking system runs from its keydown before RmlUi moves
  the focus, [docking.md](docking.md)), and between controls in text fields and dialogs. A key command runs only for a
  key that no element used: where `Rml::Context::ProcessKeyDown` says so, `SdlWindowSystem` passes the key on with its
  input event, and the shell hands it to its handler (`Shell::onUnusedKey`, `KeyCommands::press`).
  `ui::Automation::key`, and so MCP's `ui_key` and the UI tests, does the same. Widgets that act on keys must stop them,
  or the key commands run too.
- **Focus zones.** An element with a `focuszone` attribute is a focus zone, e.g. `focuszone="project"` on the project
  window's document or `focuszone="keyEditor"` on an editor. Clicking an element gives it the focus, so the zone
  is where the user last clicked or tabbed to. Keys are looked up in the innermost zone around the focus first, then
  in the zones around it, then among the bindings for everywhere: the arrow keys can select events in the project
  window and move notes in an editor (the reference's Navigate commands). A UI command gets the zone element its
  binding was found in, or for a binding for everywhere the innermost zone, so it knows which editor to zoom.
- **Plugin editors.** A plug-in editor's keys go to the plug-in host process while its window has the focus. Keys the
  editor didn't handle reach the app as `plugin.editorKey` events and run the key commands they are bound to as if the
  project window had the focus ([plugin-editor-keys.md](plugin-editor-keys.md)).
- **What doesn't run.** Nothing runs while a modal document has the focus, so typing into a dialog never edits the
  project. Lock keys (Caps Lock, Num Lock, Scroll Lock) don't change what a key does. A key held down runs its command
  once; the OS's key repeats (`KeyPress::repeat`) don't run it again, so holding Space doesn't start and stop playback
  over and over. Only a UI command with `repeats` runs again on each repeat (#2109): the key editor's
  `keyEditor.transposeUp`, `transposeDown`, `transposeOctaveUp` and `transposeOctaveDown`, so holding Up goes on
  transposing the selected notes (reference manual p. 1214). Engine commands, macros and commands with a `release`
  run once per press; the on-screen keyboard's notes play on without starting again.
- **Held keys.** A UI command with a `release` runs while its key is held, such as Forward, which winds: the key going
  up ends it (`KeyCommands::released`), whatever modifiers are still down, and so does the window losing the keyboard
  focus, which `KeyPress::focusLost` reports; a key that RmlUi can't map (a letter of another layout, a media key) is
  `KI_UNKNOWN` and ends nothing (#569). A button held starts it with `KeyCommands::start` and ends it with `release`.
  `KeyCommands::run`, which menu items, scripts (`gnubase.ui.command`) and macros use, has nothing to end it, so such a
  command runs once: it starts and ends at once, as a key pressed and released at once does (#566).
  `ui::Automation::key` and MCP's `ui_key` press and release a key, or only press (`down`) or release (`up`) it, and
  `repeat` sends one of the OS's key repeats of a key held down.

## Default key map

The reference's defaults for the commands GNUbase has so far (`ui::defaultKeyMap`):

| Keys | Command | Reference |
|---|---|---|
| Space | `transport.toggle` | Start/Stop |
| NumEnter | `transport.play` | Start |
| Num0 | `transport.stop` | Stop |
| Num1, Num2 | `transport.locate` to the left, right locator | Go to Left/Right Locator |
| Num. | `transport.locate` to the project start | Go to Project Start |
| Mod+Num1, Mod+Num2 | `transport.set` left, right to the cursor | Set Left/Right Locator to Project Cursor Position |
| Num/, Num* | `transport.toggle` cycle, record | Cycle, Record |
| C, I, O | `transport.toggle` metronome, punchIn, punchOut | Activate Metronome, Punch In, Punch Out |
| Alt+Space, Mod+Alt+Space | `transport.playProjectRange` selection, selectionSolo | Play Selection Range, Play Selection Solo |
| Alt+P, Alt+Shift+P | `transport.playProjectRange` loopSelection, loopSelectionSolo | Loop Selection, Loop Selection Solo |
| L | `locate.selectionStart` (the app's) | Locate Selection Start ([transport-bar.md](transport-bar.md)) |
| N, B | `locate.nextEvent`, `locate.previousEvent` (the app's) | Locate Next/Previous Event |
| Shift+N, Shift+B | `marker.locateNext`, `marker.locatePrevious` | Locate Next/Previous Marker |
| Shift+1 to Shift+9, Num3 to Num9 | `marker.locate` with the number | To Marker 1 to 9 |
| Mod+1 to Mod+9, Mod+Num3 to Mod+Num9 | `marker.put` with the number | Set Marker 1 to 9 |
| Shift+Num1 to Shift+Num9 | `marker.setLocators` with the number | Recall Cycle Marker 1 to 9 |
| Insert | `marker.add` | Insert Marker |
| Mod+M | `window.markers` (the app's) | Open Markers |
| Shift+Space | `transport.tapTempo` (the app's) | Tap Tempo ([tempo-track.md](tempo-track.md)) |
| Mod+T | `window.tempoTrack` (the app's) | Open Tempo Track Editor ([tempo-track.md](tempo-track.md)) |
| F7 | `window.offlineProcessing` (the app's) | Open/Close Offline Processing window ([offline-processing.md](offline-processing.md)) |
| F8 | `window.videoPlayer` (the app's) | Open/Close Video Player ([video.md](video.md)) |
| Mod+Z | `history.undo` | Undo |
| Mod+Shift+Z | `history.redo` | Redo |

The user's own keys go over these, and over a zone's below only in that zone
([below](#the-users-key-commands-and-macros)): a key of the user's that counts everywhere loses to a default of the zone
it is pressed in.

UI commands are added after the key map, so their keys are bound where the app adds them. The project window's
(`app::AppUi`, [event-display.md](event-display.md)), in the zone `project`:

| Keys | Command | Reference |
|---|---|---|
| H, G | `zoom.in`, `zoom.out` | Zoom In, Zoom Out |
| Shift+H, Shift+G | `zoom.inVertically`, `zoom.outVertically` | Zoom In/Out Vertically |
| Shift+F | `zoom.full` | Zoom Full |
| Alt+S | `zoom.toSelection` | Zoom to Selection |
| F | `view.autoScroll`, in a focused key, drum, audio part or tempo track editor its own | Auto-Scroll On/Off |
| Delete, Backspace | `edit.delete` | Delete; from the Edit menu with an editor focused what is selected there (#3004) |
| Shift+M, Shift+U | `edit.mute`, `edit.unmute` | Mute Events, Unmute Events |
| Mod+Shift+L, Mod+Shift+U | `edit.lock`, `edit.unlock` | Lock, Unlock |
| Mod+G, Mod+U | `edit.group`, `edit.ungroup` | Group, Ungroup ([parts-and-events.md](parts-and-events.md)) |
| Alt+X | `edit.splitAtCursor` | Split At Cursor |
| Mod+D | `edit.duplicate` | Duplicate |
| Mod+K | `edit.repeat` | Repeat |
| Q | `edit.quantize` (the app's, everywhere) | Quantize ([quantize.md](quantize.md)) |
| Mod+L | `edit.moveStartToCursor` | Move Event Start/Range Start to Cursor |
| U | `edit.toFront` | Move Events to Front ([comping.md](comping.md)) |
| Mod+Left, Mod+Right | `edit.nudgeLeft`, `edit.nudgeRight` | Nudge Left, Right |
| Alt+Left, Alt+Shift+Right | `edit.nudgeStartLeft`, `edit.nudgeStartRight` | Nudge Start Left, Right |
| Alt+Shift+Left, Alt+Right | `edit.nudgeEndLeft`, `edit.nudgeEndRight` | Nudge End Left, Right |
| Alt+Up, Alt+Shift+Down | `edit.nudgeTopUp`, `edit.nudgeTopDown` | Nudge Top Up, Down (selection range, [range-editing.md](range-editing.md)) |
| Alt+Shift+Up, Alt+Down | `edit.nudgeBottomUp`, `edit.nudgeBottomDown` | Nudge Bottom Up, Down |
| Mod+A, Mod+Shift+A | `edit.selectAll`, `edit.selectNone` | Select All, Select None |
| Mod+Alt+I | `edit.invertSelection` | Invert Selection |
| Left, Right | `edit.selectPrevious`, `edit.selectNext` | Navigate Left, Right |
| Up, Down | `track.selectPrevious`, `track.selectNext`, and the first event on the track while an event is selected, unless `ui.upDownSelectsTracksOnly` ([track-list.md](track-list.md)) | Navigate Up, Down |
| Alt+F2 | `track.rename` | Rename Track |
| M, S, R, W | `track.muteSelected`, `track.soloSelected`, `track.recordEnableSelected`, `track.writeSelected` | Mute, Solo, Record Enable, Write: the selected tracks (below) |
| Mod+E, Return | `editor.openClose` | Open/Close Editor ([midi-editors.md](midi-editors.md)) |
| Mod+Shift+I | `editor.editInPlace` | Edit In-Place ([in-place-editor.md](in-place-editor.md)) |
| Mod+X, Mod+C, Mod+V | `edit.cut`, `edit.copy`, `edit.paste` | Cut, Copy, Paste ([range-editing.md](range-editing.md)) |
| Mod+Shift+X, Shift+Backspace, Mod+Shift+V | `edit.cutTime`, `edit.deleteTime`, `edit.pasteTime` | Cut Time, Delete Time, Paste Time |
| Alt+V | `edit.pasteAtOrigin` | Paste at Origin |
| Shift+V | `edit.pasteRelative` | Paste Relative to Cursor |
| Mod+Shift+E | `edit.insertSilence` | Insert Silence |
| Shift+X | `edit.splitRange` | Split (range) |
| X | `audio.crossfade` | Crossfade ([fades.md](fades.md)) |
| J | `edit.snap` | Snap On/Off ([snap.md](snap.md)) |
| 1 to 9 | `tool.objectSelection`, `tool.rangeSelection`, `tool.split`, `tool.glue`, `tool.erase`, `tool.zoom`, `tool.mute`, `tool.draw`, `tool.play` | Object Selection Tool to Play Tool ([tools.md](tools.md)) |
| F9, F10 | `tool.previous`, `tool.next` | Select Previous/Next Tool |
| Alt+Shift+1 | `tool.combineSelectionTools` | Combine Selection Tools (the project window and the audio part editor, p. 253) |
| Alt+N, Alt+B | `locate.nextHitpoint`, `locate.previousHitpoint` | Locate to Next/Previous Hitpoint ([hitpoints.md](hitpoints.md)) |

M, S, R and W switch the selected tracks as their buttons do ([track-list.md](track-list.md), #2889), and
`track.monitorSelected`, which has no default key, switches their Monitor: all on if one of them is off, otherwise all
off, in one undo step (`ui::TrackList::toggleSelected`). Tracks without the switch are left out, and frozen ones for
Record Enable and Monitor; the chord and transpose tracks switch their own Mute, the chord track also its Record Enable.
W differs from the button in one case: while a track writes, a click on its button punches out and Write stays on
(pp. 872, 885), but the key turns Write off.
An editor zone that binds one of these keys keeps it.

The other edit commands ([parts-and-events.md](parts-and-events.md)) have no default keys in the reference. The
transport controls' commands (F2, the enter commands, Exchange Time Formats, P for Locators to Selection) are in
[transport-bar.md](transport-bar.md).

Activate Next Part and Activate Previous Part (`editor.activateNextPart` and `editor.activatePreviousPart`, p. 702)
have no default keys: bound by the user, they cycle the parts the focused editor shows, going round at the ends
([midi-editors.md](midi-editors.md)).
Link Project and Lower Zone Editor Cursors (`edit.linkProjectCursors`, p. 89) has no default key either: in the Edit
category, it links the lower zone's key, drum or audio part editor with the project window
([key-editor.md](key-editor.md)).

The audio part editor is the focus zone `audioPartEditor` ([audio-part-editor.md](audio-part-editor.md)): the Nudge
commands (`edit.nudgeLeft` and the five others), Snap On/Off and Auto-Scroll have their keys there too, and the nudge
commands act on the editor's selected events instead of the project window's. The Zoom category's `zoom.in`,
`zoom.out`, `zoom.inVertically`, `zoom.outVertically`, `zoom.full`, `zoom.undo` and `zoom.redo` act on the editor's
time axis, its lanes' heights and its own zoom history there. A command bound everywhere that asks which editor, such
as `edit.quantize`, looks past this zone to the zone around it (`AppUi::quantizeTarget`), as for the key editor below.

The sample editor is the focus zone `sampleEditor` ([sample-editor.md](sample-editor.md)): the same five zoom commands
(`zoom.in`, `zoom.out`, `zoom.full`, `zoom.undo` and `zoom.redo`), with H, G and Shift+F, act on its waveform display
and its own zoom history there.

The tempo track editor is the focus zone `tempoEditor` ([tempo-track.md](tempo-track.md), #3374): `zoom.in`, `zoom.out`
and `zoom.full` act on its time axis there, `zoom.undo` and `zoom.redo` do nothing, as it has no zoom history, and
Auto-Scroll (`view.autoScroll`, F) is the editor's own.

The list editor is the focus zone `listEditor` ([list-editor.md](list-editor.md), #2896).

The mixer is the focus zone `mixer` ([mixer-window.md](mixer-window.md)), in a mixer window and in the lower zone's,
also while that panel is in a window of its own: its root carries the zone, so the keys tell which mixer they came
from. Left and Right select the channel before or after the selected one there (`mixer.selectPrevious` and
`mixer.selectNext`), so the Mackie Control's navigation buttons select channels in a mixer
([mackie-control.md](mackie-control.md)).

In a focused MIDI editor these project window commands act on the editor's events, by their keys and from the Edit
menus of both windows, and leave the project window's events, zoom and tool alone (`AppUi::editorCommand`). Their keys
are bound in the zones `keyEditor` and `listEditor` too, since the editor window has no `project` zone around them:

| Commands | Key, drum and in-place editor | List editor |
|---|---|---|
| `edit.selectAll`, `edit.selectNone`, `edit.invertSelection` | The notes of the editable parts (p. 1138, #2896) | The events of the editable parts that the list shows |
| `edit.selectInLoop`, `edit.selectFromStartToCursor`, `edit.selectFromCursorToEnd`, `edit.selectUnderCursor` | What lies at least partly between the locators, begins before the project cursor, ends after it, or lies at it | The same |
| Left, Right | The previous or next note (`keyEditor.stepLeft`, `keyEditor.stepRight`, below), played with Acoustic Feedback while the key is held (p. 1137) | The previous or next event (`edit.selectPrevious`, `edit.selectNext`), a note played likewise |
| Shift+Left, Shift+Right | `keyEditor.extendLeft`, `keyEditor.extendRight`: add it to the selection | The same |
| `edit.duplicate`, `edit.repeat` | Copies of the selected notes behind them as one unit, once or as often as the Repeat Events dialog says, in one undo step (p. 1141, #2897); the copies are selected | The same with the selected events |
| `edit.nudgeLeft`, `edit.nudgeRight` | Move the selected notes by a step of the nudge grid | The same, and the four nudges of a note's start and end |
| `edit.delete` | Deletes the selected notes, or with a controller lane focused that lane's selected events (`MidiEditor::removeSelected`, #3004) | Deletes the selected events |
| `zoom.in`, `zoom.out`, `zoom.full`, `zoom.undo`, `zoom.redo` | The editor's time axis, with its own zoom history (p. 1133, #2898); an in-place editor's is the project window's, which they zoom | The project window's |
| 1 to 8, F9, F10 (`tool.*`) | The editor's tool (pp. 1192-1193, #2898); one it doesn't have, such as the play tool, changes nothing | The project window's |
| `edit.snap` | The key or drum editor's own Snap (p. 1141, #2898); in an in-place editor the project window's, which it follows (p. 1261) | The project's Snap, which the list editor's button shows |

The key editor has no nudges of a note's start and end yet: their keys do nothing there.

The key editor's element is the focus zone `keyEditor` ([key-editor.md](key-editor.md), #679), in the editor window,
the lower zone and the in-place editors: a command bound there acts on the editor whose zone it was pressed in. A
command bound everywhere that asks which editor, such as `edit.quantize` and the MIDI functions, gets the `keyEditor`
zone and looks past it (`AppUi::quantizeTarget`) to the zone around it: the editor window's, the lower zone or the
in-place editor's. While the key editor has the focus, Edit > Cut and Copy act on its selected notes as Edit > Mute
and Unmute do, and Edit > Paste inserts its lane clipboard at the project cursor; the note context menu and the
controller lanes' show their items' keys in `.menu-keys` elements.

The controller lanes' element in it is the focus zone `controllerLanes` ([controller-lanes.md](controller-lanes.md),
#2866), where Cut, Copy, Paste and Delete have their keys too: while a lane of controller events has the keyboard focus,
they and the Edit menu's items act on that lane. For every other command it counts as the key editor's zone.

| Keys | Command | Reference |
|---|---|---|
| Up, Down | `keyEditor.transposeUp`, `keyEditor.transposeDown` | Transpose by a semitone (p. 1214) |
| Shift+Up, Shift+Down | `keyEditor.transposeOctaveUp`, `keyEditor.transposeOctaveDown` | Transpose by an octave |
| Delete, Backspace | `keyEditor.delete` | Delete the selected notes; with a controller lane focused the selected controller events, with the Articulations lane focused its selected directions and attributes (pp. 1214, 1289, [controller-lanes.md](controller-lanes.md), #3004) |
| Mod+X, Mod+C, Mod+V | `keyEditor.cut`, `keyEditor.copy`, `keyEditor.paste` | Cut, Copy, Paste the selected notes: Cut and Copy put them on the lane clipboard, Paste inserts them at the project cursor; Cut and Paste are one undo step each (pp. 1133, 1156, 1189, [key-editor.md](key-editor.md), #2850). With a controller lane focused the selected controller events, pasted on that lane (pp. 1160, 1180, [controller-lanes.md](controller-lanes.md), #2866) |
| Right, Left | `keyEditor.stepRight`, `keyEditor.stepLeft` | Step input: the step input cursor a step on or back, or the held chord a step longer or shorter; with step input off the next or previous note (pp. 1137, 1220) |
| Shift+M, Shift+U | `edit.mute`, `edit.unmute` | Mute, Unmute: the selected notes, dimmed, the notes of several parts in one undo step (pp. 1139, 1243, [key-editor.md](key-editor.md)) |

The pool is the focus zone `pool` ([pool.md](pool.md), #2885), in the lower zone or a window of its own. There Delete
and Backspace (`edit.delete`) remove its selected clips and folders, never the project's events; the lower zone has the
same keys, so that they also do with the focus on the pool's tab.

The sampler panel is the focus zone `sampler` ([sampler-track.md](sampler-track.md), #1122), which a press in its
display gives the focus, in the lower zone or a window of its own; there the project window's zoom keys zoom its
display (p. 717):

| Keys | Command | Reference |
|---|---|---|
| H, G | `samplerPanel.zoomIn`, `samplerPanel.zoomOut` | Zoom In, Zoom Out |
| Shift+H, Shift+G | `samplerPanel.zoomInVertically`, `samplerPanel.zoomOutVertically` | Zoom In/Out Vertically |
| Shift+F | `samplerPanel.zoomFull` | Zoom Full |

The UI command `file.quit` (Quit, in the main menu's File menu) has Mod+Q, everywhere, and `window.onScreenKeyboard`
(Show/Hide On-Screen Keyboard, [onscreen-keyboard.md](onscreen-keyboard.md)) Alt+K. These have their keys everywhere
too (#2934, pp. 1561-1573), so that a key the user gave another command goes over them, and a key of the user's for one
of them works in every window:

| Keys | Command | Reference |
|---|---|---|
| T | `project.addTrack` | Add Track ([add-track.md](add-track.md)) |
| Shift+Delete | `track.removeSelected` | Remove Selected Tracks ([track-list.md](track-list.md)) |
| Shift+S | `window.projectSetup` | Project Setup ([project-setup.md](project-setup.md)) |
| F11 | `window.instrumentRack` | the instrument rack |
| Mod+Shift+C | `window.chordPads` | Show/Hide Chord Pads ([chord-pads.md](chord-pads.md)) |
| Mod+Num0 | `window.addWorkspace` | New workspace ([workspaces.md](workspaces.md)) |
| Alt+U | `window.updateWorkspace` | Update Workspace |

Shift+Delete removes the selected tracks in the project window, in the mixer, also in the lower zone, and in every other
window but those below. It asks first for tracks that aren't empty; the question is in the project window, which comes to
the front when the key was pressed in another one. The default key doesn't run the command where something else is
selected and deleted (`KeyCommands::keepDefaultKeysOut`): anywhere in the editor window, the sample editor, the tempo
track editor, the arranger editor and the settings window ([settings-window.md](settings-window.md)), in the lower
zone's editor, the pool, the chord pads and the sampler, also in windows of their own, and in the in-place editor. It does nothing there, except that text fields, the list editor, the
pattern editor with a step selected, the tempo track editor and the sampler's envelopes take it as Delete. A Shift+Delete
that the user gave a command, this one too, isn't kept out anywhere.

Read and Write for All Tracks (`automation.readAll`, `automation.writeAll`), the write modes (`automation.set` with
`writeMode`), punching out (`automation.punchOut`) and Automation Follows Events (`automation.followsEvents`,
[automation-panel.md](automation-panel.md)) have no default keys (#2877). Commands that come with their
tickets bring their keys, such as the mixer's F3 and Alt+F3 ([mixer-window.md](mixer-window.md)), cycle, record and the
rest of the reference's tables.

## Checks

`tests/keycommands_tests.cpp`: the keys of #2934 bound to their commands and to no other in the app, running them in the
project window and not in a text field; the user's own Shift+Delete on another command, and an own key for Remove
Selected Tracks in the mixer window; Shift+Delete in the mixer window raising the project window with its question, and
in the chord pads, the pool, the arranger editor and the settings window (in the key, drum and in-place editor:
`tests/midieditorkeys_ui_tests.cpp`) removing no track unless the user bound it; keys read and written per platform
(`Mod` as Cmd on macOS, Ctrl elsewhere; every key name reads back as written); the default key map passes the engine's
schemas on every platform and binds no keys twice in a zone; UI commands, replacing bindings and refusing unknown
commands, bad parameters and unknown keys; `check` refusing a typo in a command, parameters an engine command doesn't
take or of the wrong type, and parameters for a UI command. In the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md)),
keys pressed through `ui::Automation` start, stop and locate the transport and undo through the UI's client; the same
keys run different commands in a project zone, an editor zone inside a lower zone, an element of the lower zone and
outside any zone; lock keys don't count; a key from SDL's own event queue runs its command; and text fields, also their
arrow keys at the ends, a focused button, a focused knob and a modal dialog keep their keys, while Space and NumEnter
after a click on a button of a docking window or a panel window run their key commands and the buttons of setup panes
and dialogs keep Space (`tests/transportbar_tests.cpp`).

`tests/keycommandsdialog_tests.cpp` checks the user's key commands and macros, their presets and files (including an
import whose `format` or `version` has the wrong type), and the dialog below: its confirmations before Remove Key
Command and Defaults, Clear All also clearing the assignments of commands the dialog doesn't list, renaming a macro by
double-clicking it and pressing Return, File > Export > Key Command Assignments, the messages of an export or import
that fails, a confirmation's Cancel and Escape leaving no question behind for the next one, the tool modifiers
asking before one action takes another's keys, from Assign and from the list, and tooltips showing a control
command's keys as menus do, all of them or the exclamation mark when it has none, also after the user's key commands
change.

## The user's key commands and macros

The user changes keys and sets up macros in the key commands dialog (#161, reference manual pp. 1554-1559); both are
user settings ([settings.md](settings.md)), so MCP and Lua change them with `settings.set` like the dialog does.

- **`ui.keyCommands`** lists the commands whose keys the user changed: each a command, the parameters it runs with
  (left out for none) and all its keys (left out for none), which replace its default keys. Keys are written as in the
  default key map, with `Mod` for Ctrl (Cmd on macOS), so a file from Windows works on macOS: `ui::keySetting` writes
  them, modifiers in the order Mod, Ctrl, Alt, Shift, Meta. `KeyCommands::customize` puts them over the default
  bindings (those `bind` made, which stay as they are): a command's keys go into every zone that its default bindings
  use (Mute in the project window and the key editor, the nudge commands there and in the audio part editor),
  everywhere if it has none, and win over another command's same keys there. An entry whose command doesn't
  exist (a macro deleted, a command of another GNUbase) or whose keys can't be read is left out and logged, and stays
  in the setting.
- **`ui.macros`** lists the macros: each a name and the commands it runs one after the other, with their parameters.
  A macro is the command `macro.<name>`, which keys, menus and `gnubase.ui.command` run like any other
  (`KeyCommands::run`); a macro in a macro doesn't run, nor does a command that `check` refuses. Edit > Macros lists
  the macros, after them Key Commands... (`app::AppUi` fills the submenu when the setting changes).
- **User scripts** are commands too, `script.<name>`, which get keys and go into macros like any other
  ([scripts.md](scripts.md)); Edit > Scripts lists them.
- **Presets** are the setting `ui.keyCommandPresets`: by name, the key commands and macros (p. 1559).
  `keyCommands.savePreset {name}` saves those of the settings, or the `keyCommands` and `macros` it gets;
  `keyCommands.removePreset {name}` removes one. Loading one is `settings.set` with `ui.keyCommands` and `ui.macros`
  from it, which replaces both.
- **Files.** `keyCommands.export {path}` writes the settings' key commands and macros into a JSON file
  (`"format": "gnubase.keyCommands"`, version 1), and `keyCommands.import {path, name}` makes a preset of one, to take
  them to another computer. A file whose `format` or `version` has another type is refused with a readable message, not
  the JSON library's type error. The UI commands `keyCommands.exportFile` and `keyCommands.importFile` ask for the file
  with the OS's file dialog; an imported preset is named after the file. File > Export > Key Command Assignments (the UI
  command `keyCommands.exportAssignments`, p. 1560) writes an HTML table of every command and the keys that run it now
  (`KeyCommands::assignments`), which the user saves where they choose. Why an export or import failed shows in the
  dialog's message, or, without the dialog, in an error dialog titled after the command. Export and Import clear the
  message when they start, so an error of an earlier try doesn't stay after a retry that worked. The result callback of
  `keyCommands.export` and `keyCommands.import` clears it too when the command worked, which is what clears it when
  these commands run through MCP or Lua, without the dialog's buttons. The message wraps at spaces and breaks only a
  word that doesn't fit a line of its own, such as a long file path, inside its box, off the buttons; it is at most
  66 dp tall and scrolls beyond that. The dialog is at most 85% of the window's height, and moves back inside the
  window when it grows past its edge: when the window is too short for all of it (the macros shown in a 1024x600
  window), the rows above the message row scroll and the buttons stay in view.
- The app reads both settings when it starts and follows `settings.changed`.

## The dialog

Edit > Key Commands... (`window.keyCommands`) shows `resources/ui/key-commands.rml` in the settings window
([settings-window.md](settings-window.md)), where changes apply at once; `dialog.keyCommands` opens it as a modal
dialog. Its Lua gets
the commands with their default keys from `gnubase.ui.keyCommands()` (`KeyCommands::commands`: the UI's commands, the
engine's that change something and run without parameters, the default bindings' commands with their parameters, and
Trigger Arranger Event 1 to 9, `arranger.trigger` with `number`, without default keys ([arranger.md](arranger.md)),
Lock Record and Unlock Record, `transport.set` with `lockRecord` true and false, likewise
([recording.md](recording.md)), the automation write modes, `automation.set` with `writeMode`, likewise, and Save Mixer
Snapshot, `mixer.saveSnapshot`, and Recall Snapshot 1 to 10, the UI
commands `mixer.recallSnapshot1` to `mixer.recallSnapshot10`, likewise ([mixer-snapshots.md](mixer-snapshots.md)); not
those that need one of their parameters though none is required, such as `chordPads.trigger` and `marker.locate`, whose
schema says so with `minProperties`, `engine::needsOne`) and writes keys with `gnubase.ui.keyName`, which takes `keys`
as the settings write them, or a key event's `key` with `ctrl`, `alt`, `shift` and `meta`, and returns `keys` and
the `name` the platform shows (none for a modifier on its own).

- **The list.** The commands by category, their area (`transport`, `edit`, `macro`, ...), with their keys. Expand All
  and Collapse All open and close the categories; a search or a filter opens them all.
- **Searching.** Text typed into the search field shows the commands whose name, parameters or description contain it;
  with Press Key on, a key pressed into the key field shows the commands it runs. Reset Search clears both. The filter
  shows All, Assigned (with keys), Customized (whose keys differ from their defaults) or Unassigned commands.
- **Keys.** The selected command's keys and description. A key pressed into the key field ("Click here and press a
  key") is added to them, as Assign Additional Key does; if another command has it in the same zone, that command
  loses it, and the message says which. Escape still closes the dialog. Remove Key Command removes the key selected in
  the keys list and Defaults resets every command, each only after a confirmation the dialog's Lua opens with
  `gnubase.ui.confirm` (confirm.rml); Cancel undoes either, as it drops the dialog's changes. The confirmation clears
  its question (the global `ConfirmDialog`) however it closes, so a later one never answers to an earlier caller.
  Reset Key Command gives the command its default keys back, taking them from any command that has them now. Clear All
  removes every assignment, also those of commands the dialog doesn't list (its `kc.unlisted`).
- **Macros.** Macros shows the macros section: New Macro, Duplicate Macro, Delete Macro, and Rename Macro with the
  name in the field; double-clicking a macro in the list focuses that field to rename it, as in the reference (p.
  1558), and Return there (the dialog's OK) or Rename Macro confirms the new name, which a name another macro has is
  refused with a message. Add Command adds the command selected in the list after the selected command of the macro,
  or at its end; Remove Command, Move Up and Move Down change the macro's commands. Macros are in the list under
  `macro`, so they get keys like any command. Run Macro runs the selected macro's commands as the dialog shows them.
- **Apply, OK, Cancel.** Apply sends what the dialog shows, in one `settings.set` with `ui.keyCommands` and
  `ui.macros`, or `settings.reset` for one that the dialog leaves empty (an empty Lua table would reach the engine as
  an object); OK does the same and closes; Cancel and Escape drop it. Both first rename the selected macro to the name
  in its field if it differs, so Return after a double-click rename confirms it, and stay open with the message if the
  name is taken.
- **Presets.** The presets list, a name field, Save (applies what the dialog shows, then `keyCommands.savePreset`),
  Delete, and Import... and Export... (the file dialogs; Export applies first). Choosing a preset puts its key commands
  and macros into the dialog, for Apply or OK.

Not yet: a frame around the focused zone. While the on-screen keyboard shows, it takes most keys
([onscreen-keyboard.md](onscreen-keyboard.md)).
