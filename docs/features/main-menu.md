# Main menu

The project window's menu bar (#392, reference manual p. 55): menus whose items run the engine's commands and the UI's
own, as keys do, show their keys and are disabled while their command can't run. The menus are in
`resources/ui/project.rml`; `ui::MainMenu` (`src/ui/mainmenu.h`) runs their items, and `app::AppUi` attaches it to the
project window.

- **Items.** A `<menuitem>` with a `command` attribute runs that command through the key commands (`KeyCommands::run`,
  [key-commands.md](key-commands.md)), with the JSON object in its `parameters` attribute:
  `<menuitem command="transport.locate" parameters='{"target": "leftLocator"}'>`. An engine command goes through the
  UI's engine client, so a menu can do nothing that MCP and Lua can't; a UI command gets the window the menu is in and
  the focus zone around the item. An item of a menu bar title's menu, or of one of its submenus, runs in the zone that
  had the focus before the menu opened, as its key would (#761): when the focus goes into the menu bar or a menu, the
  menu keeps the zone of the element that had it, and it takes the focused element's zone otherwise, so an element that
  goes away and leaves the focus to its parent counts too. So Edit > Quantize and the Advanced Quantize items take the
  lower zone editor's selected notes while the lower zone has the focus, not the project window's selected parts
  (reference manual p. 368), and every other Edit item works on that zone too. A context menu's items keep the zone
  around the menu. After the item the focus goes back to the element that had it before the press on the title, or, if
  that is gone, to the nearest element around it, so the next key or menu command acts in the same zone: Edit >
  Select > All and then Delete delete the key editor's notes, not the project window's events (#3048;
  [widgets.md](widgets.md), "Menus and context menus"). An item that opens a dialog or focuses something itself leaves
  the focus there. Adding an entry is one line in the document; a new feature adds its command (engine or UI) and its
  item, e.g. Import with #92.
- **Checked when attached** (#446). `MainMenu` checks every item before it changes the document: parameters that
  aren't a JSON object, a command that doesn't exist and parameters the command doesn't take (`KeyCommands::check`, as
  for keys) throw `std::invalid_argument` naming the command, so a typo fails the tests instead of shipping a dead
  item. The transport controls check their buttons and the time display's context menu the same way
  ([transport-bar.md](transport-bar.md)).
- **Keys.** Each command item gets a `.menu-keys` element with the keys bound to the command with those parameters
  (`KeyCommands::keysFor`), all of them separated by ", " as tooltips show them, each as the platform writes it: Ctrl+Z,
  or Cmd+Z on macOS. Items of other menus, such as the key editor's note menu and the controller lanes' context
  menu, carry a `key-command` attribute instead of `command`; their `.menu-keys` element shows the keys of that command
  the same way, filled when the menu opens and when the bindings change.
- **Checked.** An item is `checked` (the theme's `menuitem.checked`) while `KeyCommands::checked` says so, what
  `KeyCommands::checkWhen` set for its command: Transport > Audio Record Mode and MIDI Record Mode check the modes that
  `transport.changed` reports as set (#531). Items of commands without `checkWhen` keep the state others give them,
  such as the Window menu's panels, which the docking checks.
- **Disabled.** An item is `disabled` while `KeyCommands::canRun` says its command can't run: what
  `KeyCommands::enableWhen` set for it, e.g. Undo and Redo while the undo history (`history.changed`) has nothing to
  undo or redo, and the project window's edit commands without the event display. The menu updates in every step of
  the shell, after the window system's input of that step, so the DOM that MCP's UI tools read is always current. Input
  from `ui::Automation` (MCP's and Lua's UI tools, the UI tests) comes outside the steps: after each click, press,
  release, key, move, drag, wheel turn, text or drop, once all of its listeners and default actions have run, the
  shell's input handler updates the menu (`Shell::onInputHandled`, set by `app::AppUi`). So the DOM is current right
  after every input, whatever changed and in whichever listener: a right click that selected a track and opened the
  context menu, a key that selected a track on its press (#1069), a tool button that dropped the selection range, a
  list view that selects its row in the click's default action (#1120), the event display that selects on the
  release, and an item's own command, such as Edit > Select > All or None (#1173). For this update the order in which
  listeners were added doesn't matter, and the menu doesn't update on every change event, such as each step of a value
  drag (#1176). A click on an item asks the item's command once more before it runs it, so a listener of the click
  that changes what the item's command can do counts (#1120), if it ran before the menu's own click listener on the
  document: a listener of an element below the document, a capture phase listener of the document, or a listener of
  the document that was added before the menu's. A bubble phase click listener added to the document after the menu
  runs after that: what it changes shows after the input, too late for that click (#1233).
- **Cost per frame** (#1901). An update asks each command once per zone whether it can run, since the enabled
  callbacks get the window and the zone, not an item's parameters, and a click asks only the clicked item's. The keys
  are worked out again only when the bindings changed (`KeyCommands::bindingsRevision`: a key bound, a UI command
  removed, the user's key commands or macros set), and an item's keys are written only when they differ from what the
  menu wrote last, without reading the DOM back. The test "the main menu asks each command once per update and writes
  keys only when the bindings change" checks that two items of one command apart in a zone are asked once, that a click
  asks only its item, and what is written when, and the `[slow][benchmark]` test "the main menu's update reports its
  time per frame" (run with `ctest -L benchmark`) reports the time of an update with the default key commands and with a
  key command of the user's for every command.
- **The menu bar** is a docking strip, `strip="menuBar"` ([docking.md](docking.md)): Menu Bar in the Set up Window
  Layout menu and the UI command `window.menuBar` show and hide it, and `ui.layout` keeps it per window. It is a
  `<menubar>`, whose titles are buttons that open the menus ([widgets.md](widgets.md), "Menus and context menus"), and
  submenus are menus inside items, marked by an arrow. With a menu open, the mouse over another title opens that title's
  menu instead; Left and Right move between the menus, and into and out of submenus; Alt on its own opens the File menu
  on Windows and Linux, and closes it again. The last title is Help (`menu.help`): it holds the context help's toggle,
  `window.help` ([context-help.md](context-help.md)).
- **Show Menu Bar in the title bar's context menu** (#444). On Windows the OS draws a window's title bar, and its
  context menu is the window's system menu: every window with a menu bar gets Show Menu Bar there, checked while its
  menu bar shows (`WindowSystem::setMenuBarShown`, which the docking system calls as it applies a window's layout).
  Picking it sends the shell `MenuBarToggled` (`Shell::onMenuBarToggled`), and `app::AppUi` runs `window.menuBar` in
  that window. The SDL window system adds the item to the system menu and subclasses the window's procedure for it,
  since Windows sends the item's `WM_SYSCOMMAND` to the window instead of posting it. Other platforms have no such
  item.
- **The system menu bar on macOS** (#443). There all menus are in the menu bar at the top of the screen (p. 55). The
  windowed app calls `AppUi::useSystemMenuBar` where the window system has such a menu bar
  (`WindowSystem::hasSystemMenuBar`: SDL's Cocoa driver). The menu bar mirrors the project window's menus: as a menu
  opens, `MainMenu::systemItems` updates them and reads their items, with their text, first key, check mark, submenus
  and whether they are disabled, so an idle frame costs nothing more. Choosing an item clicks it in the document in the
  shell's next step, so it does what it does in a window. Every window shares the menus, so their items run in the
  window with the keyboard focus, in its focus zone, as keys do, or in the project window without one, and are disabled
  while a modal dialog has the focus or a file dialog waits (`Shell::fileDialogs`). `showMacMenuBar`
  (`src/ui/macmenubar.mm`) shows them in AppKit: GNUbase's key commands run the keys, so the menu bar runs all items'
  keys only while the application has no key window (`NSApp.keyWindow`), e.g. with all windows minimized. SDL sends no
  key pressed in a window that isn't its own, such as a file dialog or the About panel, so there the menu bar runs the
  application menu's keys, e.g. Cmd+Q, which a waiting file dialog disables, and closes the window with Cmd+W. All
  other keys are that window's and don't reach the project behind it. The application menu is SDL's
  (About, Services, Hide, Hide Others, Show All) with GNUbase's Preferences and Quit, which are not in the Edit and File
  menus then; Quit, Cmd+Q, runs `file.quit`. SDL's own Window menu goes, whose Cmd+W and Cmd+M closed and minimized the
  window besides running GNUbase's commands. The windows' menu bars are hidden, the reduced ones too
  (`Docking::hideMenuBars`), with Menu Bar in the layout menus, and there is no `window.menuBar`. While a menu is open
  AppKit has the main thread, and the shell works and draws from a timer in its event loop
  ([architecture.md](../architecture.md), "The OS's own event loops"). A list built again meanwhile, such as the recent
  projects, keeps its items valid: a chosen item clicks the one with the same text and attributes that took its place
  (#3099). If a modal dialog or a file dialog opened meanwhile, a chosen item does nothing. MCP's `ui_menu_bar` and
  Lua's `gnubase.ui.menu_bar` list the menus and choose an item ([ui-automation.md](ui-automation.md)). The UI tests'
  windows keep their menu bars on macOS, unless a test calls `useSystemMenuBar`, so that they click the same menus
  everywhere.
- **Other windows' reduced menus** (#444). Windows other than the project window have their own menu bars with fewer
  menus, in their documents, each a `strip="menuBar"` that `ui.layout` keeps per window, and `app::AppUi` attaches a
  `ui::MainMenu` to each when it opens the window. They are hidden until the user shows them, so that they take no
  room from the faders and the note display. A mixer window (`resources/ui/mixer.rml`) has File (Save, Save As...,
  Quit), Edit (Undo, Redo, Key Commands...), Studio (Mixer to Mixer 4, On-Screen Keyboard, Studio Setup...) and Window
  (Windows...) (p. 55). Its Set up Window Layout pane has Menu Bar too, GNUbase's own addition for platforms whose
  title bar has no Show Menu Bar item. The editor window (`resources/ui/editor.rml`) has File, Edit (Undo, Redo, Cut,
  Copy, Paste, Delete, Mute, Unmute, Duplicate, Repeat..., the Select submenu, Quantize, Reset Quantize, Quantize
  Panel), MIDI (#2899: Open Key, Drum and List Editor, Transpose Setup..., Rule Editor..., Articulation Map Setup...,
  Drum Map Setup..., O-Note Conversion, Note Expression and Functions, as in the project window) and Window. Its MIDI
  items run on the notes selected in the editor, or without any on those of its editable parts, and are disabled while
  it shows none; Articulation Map Setup opens for the active track. Their dialogs open over the editor window, and
  Quantize Panel brings the window the panel is in to the front. The window has no such pane, so its menu bar is hidden
  by default only on Windows, whose title bar can show it, and shows elsewhere (`default="title-bar"`, #2092).

## Menus

| Menu | Items |
|---|---|
| File | New Project, Open..., Close Project (`file.close`, Mod+W), Recent Projects (the recent projects that still exist, [project-files.md](project-files.md)); Save, Save As..., Back up Project..., Save as Template..., Save New Version, Revert ([project-files.md](project-files.md)); Import (Audio File... `file.importAudio`, Audio CD... `file.importAudioCd`, [audio-cd-import.md](audio-cd-import.md), Audio from Video File... `file.importVideoAudio`, MIDI File... `file.importMidi`, [file-import.md](file-import.md); Tempo Track... `file.importTempo`; Markers... `file.importMarkers`, [markers.md](markers.md); AAF... `file.importAaf`, [aaf.md](aaf.md); OMF... `file.importOmf`, [omf.md](omf.md); Tracks from Project or Track Archive... `file.importTracks`, [track-presets.md](track-presets.md)); Export (Audio Mixdown... `file.exportMixdown`, Quick Audio Export... `file.quickExport`, [mixdown.md](mixdown.md); Video... `file.exportVideo`, [video.md](video.md); Tempo Track... `file.exportTempo`, [tempo-track.md](tempo-track.md); Markers... `file.exportMarkers`; AAF... `file.exportAaf`, [aaf.md](aaf.md); OMF... `file.exportOmf`, [omf.md](omf.md); Selected Tracks... `file.exportTracks`, [track-presets.md](track-presets.md); Key Command Assignments... `keyCommands.exportAssignments`, [key-commands.md](key-commands.md)); Quit (`file.quit`, Mod+Q) |
| Edit | Undo, Redo; Delete; Functions (Split at Cursor, Split Loop, Duplicate, Repeat..., Fill Loop, Convert to Real Copy); Select (All, None, Invert, In Loop, From Start to Cursor, From Cursor to End, All on Selected Tracks, Events under Cursor, Left and Right Selection Side to Cursor); Move (Event Start to Cursor, Event End to Cursor, Event/Range to Selected Track, Events to Front `edit.toFront`, Events to Back `edit.toBack`, [comping.md](comping.md)); Group, Ungroup (`edit.group`, `edit.ungroup`, [parts-and-events.md](parts-and-events.md)); Zoom (Zoom In, Zoom Out, Zoom Full, Zoom to Selection, Zoom to Selection (Horiz.), Zoom In Vertically, Zoom Out Vertically, Undo Zoom, Redo Zoom, [event-display.md](event-display.md)); Render in Place (Render (with Current Settings), Render Settings...), Freeze/Unfreeze (Selected Tracks..., Selected Tracks (with Current Settings)) (`track.renderSelected`, `track.renderSettings`, `track.freezeSelectedSettings`, `track.freezeSelected`, [render-in-place.md](render-in-place.md)); Mute, Unmute, Lock, Unlock; Quantize (`edit.quantize`, Q), Reset Quantize, Quantize Panel (`window.quantizePanel`), Advanced Quantize (Quantize MIDI Event Lengths, Quantize MIDI Event Ends, Freeze MIDI Quantize, Create Groove Quantize Preset, [quantize.md](quantize.md)); Open/Close Editor, Open Editor in Lower Zone (`editor.openClose`, `window.lowerZoneEditor`, [midi-editors.md](midi-editors.md)); Load Drum Map..., Save Drum Map... (`drumMap.load`, `drumMap.save`, [drum-editor.md](drum-editor.md)); Automation Follows Events (`automation.followsEvents`, checked while on, [automation-panel.md](automation-panel.md)); Macros (the user's macros, `macro.<name>`, and Key Commands...), Key Commands... (`window.keyCommands`, [key-commands.md](key-commands.md)); Profile Manager... (`window.profiles`, [profiles.md](profiles.md)); Preferences... (`window.preferences`, [preferences.md](preferences.md)) |
| Media | Media Browser (`window.mediaBrowser`, F5) and Media Rack (`window.mediaRack`) ([media-rack.md](media-rack.md)); Open Pool Window (`window.pool`, Mod+P); Select in Project (`pool.selectInProject`); Import Medium... (`pool.import`); Extract Audio from Video File... (`pool.extractAudio`, [file-import.md](file-import.md#audio-from-video-files)); Create Folder; Remove Unused Media... (`pool.removeUnusedMedia`); Empty Trash... (`pool.emptyTrash`); Find Missing Files... (`pool.findMissing`); Remove Missing Files; Conform Files ([pool.md](pool.md)); Clean Up Media Folders... (`pool.cleanup`, [pool.md](pool.md)); Prepare Archive ([backup.md](backup.md)) |
| Transport | Start, Stop, Start/Stop, Record, Lock Record, Unlock Record ([recording.md](recording.md)); Audio Record Mode (Keep History, Cycle History + Replace, Replace, [recording.md](recording.md)); MIDI Record Mode (New Parts, Merge, Replace, [midi-recording.md](midi-recording.md); Mix, Overwrite, Keep Last, Stacked, Mix-Stacked (No Mute), [cycle-recording.md](cycle-recording.md)); Rewind, Forward, Fast Rewind, Fast Forward, Nudge Cursor Left, Nudge Cursor Right ([transport-bar.md](transport-bar.md)); Go to Project Start, Go to Project End; Locators (Go to Left/Right Locator Position, Set Left/Right Locator to Project Cursor Position, Exchange Left & Right Locator Positions); Set Project Cursor Position (Locate Selection Start/End, Locate Next/Previous Marker, Locate Next/Previous Event); Video Follows Editing (`transport.toggle` `videoFollowsEditing`, [video.md](video.md)); Project Synchronization Setup... (`window.syncSetup`), Activate External Sync (`sync.toggleExternal`) ([sync.md](sync.md)); Ableton Link (`link.toggle`), Ableton Link Start Stop Sync (`link.toggleStartStopSync`) ([link.md](link.md)); Transport Bar (`window.transportBar`), checked while it shows, and Transport Panel (`window.transportPanel`) ([transport-bar.md](transport-bar.md)) |
| Project | Add Track...; Project Input Transformer... `project.inputTransformer`, [midi-rules.md](midi-rules.md); Project Rule Editor... `project.ruleEditor`, [project-rules.md](project-rules.md); Tempo Track (Open Tempo Track Editor, Activate Tempo Track, Tempo Detection... `tempo.detection`, [tempo-detection.md](tempo-detection.md); Process Tempo... `tempo.openProcessTempo`, Process Bars... `tempo.openProcessBars`, [time-warp.md](time-warp.md)); Chord Track (Chords to MIDI `track.chordsToMidiSelected`, Create Chord Events `track.createChordEventsSelected`, Set up Musical Scales... `window.musicalScales`, Show/Hide Chord Editor `window.chordEditor`, [chord-track.md](chord-track.md)); Show/Hide Chord Pads (`window.chordPads`, [chord-pads.md](chord-pads.md)); Remove Selected Tracks, Remove Empty Tracks, Duplicate Tracks; Track Folding; Auto Fades Settings... (`project.autoFades`, [fades.md](fades.md)); Project Setup... (`window.projectSetup`, [project-setup.md](project-setup.md)) |
| Audio | Bounce Selection... (`audio.bounceSelection`, p. 246, [bounce-selection.md](bounce-selection.md)); Offline Processing... (`window.offlineProcessing`), Processes (Fade In, Fade Out, Gain, Invert Phase, Normalize, Pitch Shift, Remove DC Offset, Resample, Reverse, Silence, Stereo Flip, Time Stretch), Remove Processing, Make Processing Permanent (pp. 575-598, [offline-processing.md](offline-processing.md)); Extensions (the installed extensions, Open Extension Editor `audio.openExtension`, Make Extension Permanent `audio.makeExtensionPermanent`, Remove Extension from Selected Events `audio.removeExtension`, pp. 703-709, [extensions.md](extensions.md)); Invert Phase On/Off (`audio.invertPhase`, pp. 276-277, [parts-and-events.md](parts-and-events.md)); Fades (Fade In to Range Start, Fade Out from Range End, Adjust Fades to Range, Crossfade (X), Remove Fade In, Remove Fade Out, Remove Fades, Open Fade Editor(s), [fades.md](fades.md)); Advanced (Detect Silence... `audio.detectSilence`; Close Gaps (Crossfade), Close Gaps (Time Stretch), Delete Overlaps ([hitpoints.md](hitpoints.md)); Set Definition from Tempo... `audio.setDefinitionFromTempo`, Copy Warp Markers from Selected Event `audio.copyWarpMarkers`, Paste Warp Markers to Selected Events `audio.pasteWarpMarkers`, [time-warp.md](time-warp.md)), Spectrum Analyzer (`audio.spectrumAnalyzer`), Statistics (`audio.statistics`) ([audio-functions.md](audio-functions.md)); Find Selected in Pool (`audio.findSelectedInPool`, [pool.md](pool.md)); Generate Harmony Voices... (`audio.generateHarmonyVoices`, pp. 690-691, [harmony-voices.md](harmony-voices.md)); Create Sampler Track (`audio.createSamplerTrack`, [sampler-track.md](sampler-track.md)); Realtime Processing (Flatten Realtime Processing `audio.flatten`, Unstretch Audio `audio.unstretch`, [warp.md](warp.md)) |
| MIDI | Open Key Editor, Open Drum Editor, Open List Editor (`editor.openKey`, `editor.openDrum`, `editor.openList`, [midi-editors.md](midi-editors.md), [drum-editor.md](drum-editor.md), [list-editor.md](list-editor.md)), Open In-Place Editor (`editor.openInPlace`, [in-place-editor.md](in-place-editor.md)); Transpose Setup...; Rule Editor... `midi.ruleEditor`, [midi-rules.md](midi-rules.md); Articulation Map Setup... `midi.articulationMapSetup`, [articulation-maps.md](articulation-maps.md); Merge MIDI in Loop..., Dissolve Part..., Bounce MIDI, Repeat Loop (`editor.repeatLoop`, [midi-editors.md](midi-editors.md)); Freeze MIDI Modifiers `midi.freezeModifiersSelected`, [midi-modifiers.md](midi-modifiers.md); Functions (Legato, Fixed Lengths, Fixed Velocity, Pedals to Note Length; Delete Overlaps (mono), Delete Overlaps (poly), Delete Doubles, Delete Controllers, Delete Continuous Controllers, Restrict Polyphony..., Thin Out Data; Reverse, Mirror, [midi-functions.md](midi-functions.md); Calculate Tempo from MIDI Events... `midi.calculateTempo`, [tempo-detection.md](tempo-detection.md)) |
| Studio | Mixer, Mixer in Project Window, Mixer 2, 3 and 4 (`window.mixer`, `window.lowerZoneMixer`, `window.mixer2` to `window.mixer4`, [mixer-window.md](mixer-window.md)), Control Room (`window.controlRoom`, [control-room.md](control-room.md)), Head Tracking (`window.headTracking`, [head-tracking.md](head-tracking.md)), Audio Performance Monitor (`window.performanceMonitor`, [performance.md](performance.md)), Video Player (`window.videoPlayer`, F8, [video.md](video.md)), On-Screen Keyboard (`window.onScreenKeyboard`, Alt+K, [onscreen-keyboard.md](onscreen-keyboard.md)), Plug-in Manager (`window.pluginManager`, [plugin-manager.md](plugin-manager.md)), More Options > MIDI Device Manager (`window.midiDeviceManager`, [midi-devices.md](midi-devices.md)), Max. Record Time (`window.maxRecordTime`, [recording.md](recording.md)), MMC Master Panel (`window.mmcMaster`, [sync.md](sync.md)) and System Component Information (`window.systemComponents`, [plugin-manager.md](plugin-manager.md#system-component-information)), Studio Setup... (`window.studioSetup`, [studio-setup.md](studio-setup.md)) |
| Workspaces | Add Workspace... (`window.addWorkspace`), Update Workspace (`window.updateWorkspace`), Organize... (`window.workspaces`), No Workspace and the workspaces ([workspaces.md](workspaces.md)) |
| Window | Hide Plug-in Windows (`window.hidePluginWindows`, checked while hidden), Close All Plug-in Windows (`window.closePluginWindows`, [instrument-rack.md](instrument-rack.md)); Windows... (`window.windows`, [workspaces.md](workspaces.md)) |
| Help | Context Help (`window.help`, [context-help.md](context-help.md)) |

The other menus of the reference and their items come with the features
they run. Quitting waits for the shell's next step, since it closes every window.

## Not yet

A reduced menu for the sample editor's window, which isn't a docking window yet. On macOS, Window menu items for
Minimize, Zoom and Toggle Full Screen (Ctrl+Cmd+F), which SDL's Window menu had; the title bar's buttons do these.

## Checks

`tests/mainmenu_tests.cpp` drives the project window in the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md)) with
`ui::Automation` clicks, as MCP's `ui_click` does: Studio > Studio Setup opens the settings window on the studio setup
and closes the menu; items show their keys per platform; Transport > Locators > Go to Right Locator Position sends `transport.locate`
with its parameters through the UI's client; Edit > Select > All and Edit > Delete run the event display's commands;
Transport > Audio Record Mode and MIDI Record Mode set the modes and check the one set, also when another client set it;
Transport > Rewind, Forward, Fast Rewind, Fast Forward and Nudge Cursor Left and Right step the cursor once; Undo and
Redo are disabled and enabled as the history changes, and a disabled item ignores clicks; Edit > Select > All and None,
and a Ctrl-click on a part that takes it out of the selection on the release, enable and disable Quantize right after
the click; a click listener of the item, or of the document added before the menu, that lets the item's command run
makes the click run it, and one added to the document after the menu only the next click; every input of
`ui::Automation` (move, click, drag, press, release, wheel, key down, up and press, text and drop) runs the shell's
input handler once, after the input's listeners and the shell's unused key and key release handlers (#1233); `canRun`
and `enableWhen`; the menu bar hidden from Set up Window Layout and shown with `window.menuBar`; File > Quit quits; File
> Recent Projects lists the recent projects that still exist, newest first, and is disabled with none, opens the chosen
one after the unsaved changes question, and follows saves, opens, new projects and projects forgotten elsewhere; and the
File menu's Import item shows its arrow, the mouse moves from File to Edit, Right and Left move to Media and back, and
Alt opens and closes the File menu (mouse moves and key presses, as MCP's `ui_move` and `ui_key` do). A menu with an
item whose command doesn't exist or is empty, whose parameters an engine command doesn't take or has of the wrong type,
that gives a UI command parameters, or whose parameters aren't a JSON object throws and leaves the document as it was;
`tests/midieditorkeys_ui_tests.cpp` checks that Delete after Edit > Select > All, chosen with the mouse, and after a mode
of the Solo Editor Mode menu acts on the key and list editor in the lower zone and in the editor window (#3048); a
mixer window's and the editor window's menu bars, hidden at first (the editor window's only on Windows, and hidden with
`window.menuBar` elsewhere, #2092), show, hide and show again from Show Menu Bar in their title bar's context menu (on
Windows, picked by sending the system menu's `WM_SYSCOMMAND` to the window, which also checks the item's check mark;
`window.menuBar` elsewhere), Edit > Undo in each takes back the track added last, and the mixer's Set up Window Layout
pane hides its menu bar while the project window's stays; the project window, the transport panel and the time display
window open, and every `command` in the documents and fragments of `resources/ui` passes `KeyCommands::check`, as does
every command their buttons run from Lua with `gnubase.ui.command`.
For the OS's menu bar (#443): its items run in the window with the focus and in its focus zone, and
`AppUi::useSystemMenuBar` hides the menu bars and Menu Bar in the layout menus and gives the menus, whose items are
disabled while a modal dialog or a file dialog waits, on every platform; `tests/macmenubar_tests.mm` checks AppKit's
menu bar on macOS: it has the project window's menus, choosing Studio > Studio Setup opens the settings window on
the studio setup, Cmd+Q quits through `file.quit`, and with a panel as the key window, which isn't SDL's, Cmd+Q still
chooses Quit, Cmd+W closes the panel and other keys choose nothing.
