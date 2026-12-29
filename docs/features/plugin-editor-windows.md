# Plug-in editor windows (#69)

A plug-in's editor is a window of its plug-in host process, never of GNUbase
([plugin-api.md](../plugin-api.md#editors-across-processes) has the reasons). `plugin.openEditor`,
`plugin.resizeEditor`, `plugin.setEditorShown` and `plugin.closeEditor` drive it
([plugin-slots.md](plugin-slots.md#editors-69)). In the Inserts rack the edit button of a slot opens and closes it, and
adding an effect opens it too; if the plug-in has no editor or can't open it, the rack's control panel opens with the
parameters instead, which the slot's name always does. Edit Instrument in the instrument rack and the inspector opens a
hosted instrument's own editor the same way, falling back to the generic panel when it has none. Window > Hide Plug-in
Windows and Close All Plug-in Windows cover the open editors along with the instrument panels (reference manual pp.
566, 983). In the reference a click on the slot itself opens the plug-in's control panel (reference manual p. 563).

## Frame windows

An embedded editor lives in a **frame**: a top-level window the host process makes for it (`plugin::remote::EditorFrame`,
made by `pluginhost::EditorFrames`), so that the plug-in's view and its parent are in the same process and thread. The
`PluginStub` of the plug-in owns the frame:

- It is made with the editor and becomes its parent when the editor is first shown, after the scale is set. Its content
  has the editor's size by then, its title is the plug-in's name, and the user can drag its border if the editor can be
  resized. Many plug-ins build their whole view when they get their parent, so `guiShow` has the deadline of a job.
- A size from the engine or from the plug-in (`HostGui::guiRequestResize`) resizes the frame. While the user drags the
  border, the frame offers only sizes the editor takes (`guiAdjustSize`); the editor gets the new size, and the engine
  announces it as `plugin.editorResized`.
- Closing it hides it at once and reports `guiClosed`; the engine then destroys the editor and announces
  `plugin.editorClosed`.

`plugin.openEditor` opens an embedded editor unless `floating` is set, and the other kind if the plug-in only has that
one. A floating editor is a window of the plug-in's own, without a frame.

The host has frames on **Windows** and **macOS** so far, and an embedded VST3 editor opens in its plug-in's frame there
([plugin-hosting.md](plugin-hosting.md#vst3-editor)). On Linux the CLAP adapter reports that embedded editors
aren't supported, so only plug-ins with floating editors open one, and an embedded VST3 editor cannot show.

## Docked editors

`plugin::GuiDock`, which the proxy offers as it does `GuiCapture`, puts an open editor's frame over an area of the
desktop, so that the editor shows inside one of Kuhbeat's windows, such as an [extension](extensions.md)'s in the lower
zone. The frame can't be a child of that window, since that would tie the two processes' input queues together: a
hanging plug-in would then hang Kuhbeat. Instead it loses its title bar and borders, and whoever docked it moves it
along with the area. The area is in the desktop's own pixels, also for a host process whose windows Windows scales. An
editor that can be resized gets the area's size, another one is cut off at the area's edges. The editor's own resize
requests leave the frame as it is, until it is undocked. Only the frames on Windows can do this so far.

The frame stays in front of all of Kuhbeat's windows, as every frame does (below). So whoever docked it puts it off the
desktop while the window under it is minimized or another of Kuhbeat's windows covers the area (`ui::Shell::covered`,
which asks Windows for the order of the windows).

## Windows

- OLE is initialized on the main thread of every host process, scan hosts too, before a plug-in file is loaded.
- The host process's main loop handles the window messages of its main thread between the engine's requests, 50 times a
  second, whether an editor is open or not: plug-ins also post work to that thread or use timers (#2941). While the user moves or resizes a frame or has its menu open, Windows runs a message loop of its own; a timer
  of the frame then serves the engine's requests. They wait while a plug-in runs a loop of its own, such as a menu.
- The frames have no owner, since that would attach the input queues of the two processes, and stay off the taskbar
  (`WS_EX_TOOLWINDOW`). To be in front of GNUbase's windows, the host's windows are topmost while GNUbase or one of its
  plug-in hosts is the active application. When another application becomes active, they go right behind its window. The
  host process learns of that from Windows (`EVENT_SYSTEM_FOREGROUND`), so nothing passes between the processes. This
  covers floating editors too. The windows keep their order among each other, and none goes in front of the active one:
  a frame that opens while another application is active starts right behind its window.
- A frame shows without taking the keyboard focus, so key commands go on working in GNUbase. The keys an editor with the
  focus doesn't use reach GNUbase too ([plugin-editor-keys.md](plugin-editor-keys.md)).
- While GNUbase is minimized, that is every window it shows, the host process hides its windows, floating editors too,
  and shows them again when GNUbase is restored. It hears of that from Windows (`EVENT_SYSTEM_MINIMIZESTART` and
  `EVENT_SYSTEM_MINIMIZEEND` of the engine's process). The engine isn't told: its `shown` is what the user and the
  plug-in asked for, and an editor in a frame that is shown or hidden meanwhile comes back that way. A floating editor
  that is hidden meanwhile shows again, since the host process doesn't know which windows are its. There is no picture
  of an editor while GNUbase is minimized. A host process that starts meanwhile looks whether GNUbase is minimized.

### Scaling

`plugin.openEditor` has the UI scale (`scale`, the user setting `ui.scale` by default). The host process multiplies it
by the scale of the frame's monitor and gives that to the editor (`guiSetScale`) before the editor gets its frame:

- **The editor takes it:** its frame is aware of the monitors' scales (per monitor, version 2), so the editor draws
  sharp in the monitor's pixels and its sizes, also those the engine has, are in them. When the frame comes to a
  monitor with another scale (`WM_DPICHANGED`), the editor gets the new one, the frame takes the size the editor then
  has, and `plugin.editorResized` follows.
  A plug-in may make its window in `guiCreate`, before the frame is aware, and Windows refuses a parent of another
  awareness for it (`SetParent`). So once the editor took the scale, the host process makes it again in the frame's
  awareness and gives it the scale again, which is why `guiSetScale` has the deadline of a job. If the editor can't be
  made again, it doesn't open.
- **It doesn't**, as VST3 editors without `IPlugViewContentScaleSupport` and all FST editors: Windows scales the frame
  as a whole, so it has the right size but is blurred, and the UI scale has no effect.

Windows runs a thread's code with the awareness of the window whose message it handles. For everything else, the
engine's requests and the idle passes, the stub sets it to the frame's (`EditorFrame::threadContext`) while there is
one, so that what a plug-in opens in its frame is as aware as that. The first `guiCreate` and `guiSetScale` run unaware,
as the frame isn't aware before the editor took the scale.
A new UI scale counts for the editors opened after it. An LV2 editor always takes the scale, as LV2 has no way to say
whether it did: one that ignores it is small on a monitor with a higher scale.

Only the app with its windows shows the frames (`HostManager::setVisibleEditors`, `--editors visible` for the host
process). Headless runs and tests open the same frames where no monitor shows them. A floating editor is the plug-in's
own window and shows wherever the plug-in puts it, also in a headless run.

## Pictures (#75)

`plugin.saveEditorScreenshot` saves a picture of a slot's open editor as a PNG file, a background job, and the MCP tool
`plugin_editorScreenshot` returns the same picture as image content, with and without GNUbase's UI. The picture is the
frame's content, the plug-in's own part, in the frame's pixels.

- The proxy offers the engine `plugin::GuiCapture` for a plug-in with an editor. Its host process takes the picture
  (`EditorFrame::capture`) and answers with the pixels; the engine writes the PNG file (`engine/media/png.h`). The MCP
  server runs the command into a temporary file and reads that.
- On Windows the frame and the views in it paint for the picture (`RedrawWindow`, `PrintWindow`), whether other windows
  cover it or no monitor shows it: Windows doesn't ask a window outside every monitor to paint by itself. The picture
  comes from the compositor, once that has what they painted (`DwmFlush`), so it also has what a view presents through a
  flip-model swap chain. A view that only ever draws by itself, not when Windows asks it to
  paint, through OpenGL or an older kind of swap chain, may come out blank.
- On macOS the view draws into the picture (`cacheDisplayInRect:toBitmapImageRep:`), with one pixel per point, also
  while the frame is hidden because another application is active. What a view draws with the GPU (Metal, OpenGL) may
  come out blank.
- The job waits for the editor's jobs sent before it, so an open and a picture can go out together. It fails while no
  editor is open or the plug-in has it hidden, and for a floating editor, which has no frame.

## macOS

The host process's main loop runs the main run loop, and with it the main dispatch queue, between the engine's requests,
50 times a second and without waiting in it, so that plug-ins get their blocks, timers and other sources (#2941). Once
an editor opened, the process is an AppKit application without a Dock icon or a menu bar, and the main loop sends
AppKit's events to its windows. Each turn has an autorelease pool of its own.

- The frames (`editorframes.mm`) are panels that take the keyboard focus on a click without making the host process the
  active application, so GNUbase keeps its menu bar.
- They float in front of GNUbase's windows while GNUbase or one of its plug-in hosts is the active application, and are
  hidden while another one is, as the palettes of macOS applications are.
- While the user drags a control or a frame's border, or has a menu or a dialog of the plug-in open, AppKit runs a loop
  of its own, often for seconds. A timer in it serves the engine's requests.
- Sizes are in points; macOS scales the views itself.

## Tests

- `tests/editorframes_tests.cpp` (Windows) drives the frame of the test format's editor from outside the host process:
  its size, title, style and the view in it, resizing and closing by the user, the engine and the plug-in, the sizes it
  offers while the user drags its border, an editor that takes long to build its view, its place in front of GNUbase's
  windows but not of another application's, docked over an area and back, the editor the user activates in front of the others, and the engine's
  requests while Windows runs a message loop of its own. Also its picture, on no monitor: the size, the colors of what
  the view painted, and none of a hidden or a floating editor. Also the keys the editor doesn't use, that the frames
  hide and show with GNUbase's windows, and the frame of an editor that takes a scale, on a monitor with another one
  too, and of one that refuses, also when the editor makes its view in `guiCreate`.
- `tests/mcptools_tests.cpp` takes the picture through MCP, as image content and as a file, right after asking for the
  editor, and checks why there is none of a closed or floating one.
- `tests/au_adapter_tests.mm` (macOS) opens the frame of an Audio Unit's view in a host process and checks its size, a
  resize by the engine, its picture and that it goes with the editor. How the frames follow the active application and
  the user's dragging has no test.
- `tests/clap_adapter_tests.cpp` checks the adapter's embedded editors.
- `tests/vst3_editor_tests.cpp` (Windows) opens a VST3 editor in its host process's frame: the frame's size, the view's
  resize request that resizes it, hiding and showing, and closing that destroys the frame.
- `tests/inserts_ui_tests.cpp` checks the edit button, opening an effect's editor when it is added, Hide and Close All
  Plug-in Windows for hosted editors, and the key commands for `plugin.editorKey` events.
- `tests/instrumentrack_ui_tests.cpp` checks the instrument rack's and inspector's Edit Instrument opening a hosted
  instrument's own editor, also showing it again when Window > Hide Plug-in Windows hid it.
- `tests/pluginhost_tests.cpp` checks `plugin.setEditorShown`, and that work a plug-in posts to its main thread runs
  without an editor, on Windows and macOS. On Windows the test format refuses to load a plug-in file before COM is
  initialized, in scan hosts too.

## Not yet

- A click on the slot name of a hosted plug-in opens its own editor (reference manual p. 563); today it opens the rack's
  control panel with the parameters.
- Frames on X11 and Wayland, and docked ones on macOS.
- The editor header.
- Allow Window to be Resized, per plug-in (reference manual p. 565), for an editor that takes the scale but doesn't
  draw at it, and User Interface Scaling per editor.
- On macOS, hiding the editors while GNUbase is minimized, and the keys an editor didn't use.
