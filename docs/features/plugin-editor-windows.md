# Plug-in editor windows (#69)

A plug-in's editor is a window of its plug-in host process, never of GNUbase
([plugin-api.md](../plugin-api.md#editors-across-processes) has the reasons). `plugin.openEditor`,
`plugin.resizeEditor`, `plugin.setEditorShown` and `plugin.closeEditor` drive it
([plugin-slots.md](plugin-slots.md#editors-69)). In the Inserts rack a click on a slot opens it (reference manual p.
563) or shows it again if it is hidden, the slot's edit button opens and closes it, and adding an effect opens it too;
if the plug-in has no editor or can't open it, the rack's control panel opens with the parameters instead. Switch to
Generic Editor in the slot's context menu and in the editor's header opens that panel any time. Edit Instrument in the
instrument rack and the inspector opens a hosted instrument's own editor the same way, falling back to the generic panel
when it has none. Window > Hide Plug-in Windows and Close All Plug-in Windows cover the open editors along with the
instrument panels (reference manual pp. 566, 983).

## Header

An embedded editor also gets a **header**: a slim borderless window of GNUbase's own
(`resources/ui/plugin-editor-header.rml`, `app::AppUi::updatePluginEditorHeader`) that sits above the editor's frame and
is as wide as it. The host process reports the frame's outer rectangle on the desktop through the `GuiFrame` extension:
`plugin.openEditor` and `plugin.editorOpened` have it as `frame` (`x`, `y`, `width`, `height`), and
`plugin.editorFrame` follows the user's moves and resizes, which `EditorFrame` reports from the frame window. On macOS the
rectangle is in points from the primary monitor's upper left corner, and on X11 it has the window manager's borders
(`_NET_FRAME_EXTENTS`) and comes once that has placed the window, so `plugin.editorOpened` may have none. The header
hides with the editor (`plugin.editorHidden` and `plugin.editorShown`), closes with it or with Close All Plug-in
Windows, and has no window of its own for a floating editor or a docked frame. It is a utility window without keyboard
focus, so clicking it doesn't take the keys from the editor; its buttons are for the mouse, like a panel's, and Window >
Windows leaves it out.

The window is 32 dp high, and a menu that opens in it needs more room, which no window of GNUbase's grows for: the
header's window grows for the room a menu asks for (`g_menuOpenEvent`, as a floating strip's window does, #2443), down
as far as its monitor's usable area goes and up for the rest, and gets its bounds back once no menu is open in it
(`AppUi::growPluginEditorHeader`). A menu that a second, taller one replaces keeps the bounds the header had without a
menu, so the header goes back to its own height, and a header whose window closes forgets them, so the next one opens at
its own bounds.

A press closes an open menu, as one outside it does, and a move, a key or the wheel leaves it open. The header never has
the keyboard focus, so a click into another window of GNUbase's reaches none of its elements: `Shell::onInput` tells the
window a mouse button went down in, and the header closes its menus. A click into the editor belongs to the host process,
which reports it as `plugin.editorPressed` through the `HostGui` extension: its message loop sees the presses of the
editor's windows, as it sees the keys the editor doesn't handle, and the plugin's stub passes them on
(`EditorFrameListener::framePressed`). On macOS the frame's window sees every press in it. On X11 a view selects its
presses itself, which no other program can then, so the host process listens to the mouse buttons of the whole X server
(raw events of the X Input Extension, through libXi, without which a press leaves the menu open) and looks whose window
the pointer is over. A press in another application still leaves the menu open.

The header also stays with its frame, in the layer the host processes keep their frames in (see below,
`WindowSpec::frameLayer`, `SdlWindowSystem::followLayerWindows`):

- **Windows:** it is topmost while GNUbase or one of its plugin hosts is the active application, otherwise right behind
  the active one's window, and it is put away while every window GNUbase shows is minimized, as the hosts put their
  frames away. Windows tells both with `EVENT_SYSTEM_FOREGROUND` and `EVENT_SYSTEM_MINIMIZESTART` and
  `EVENT_SYSTEM_MINIMIZEEND`.
- **macOS:** it floats as the frames do, on every space, and is put away with them while another application is the
  active one, Kuhbeat is minimized, or the space that shows has no window of Kuhbeat's.
- **X11:** it belongs to the window of Kuhbeat's that the user was in last, as the frames do, so the window manager does
  the rest.

**On native Wayland** no program knows where a window is or can move one, so nothing can be glued to a frame. The header is
a window with a title bar there, named after the plug-in (`name` in `plugin.editorOpened`), which the user puts where it
suits them. It belongs to Kuhbeat's window, as the frame does, and hides and closes with the editor.

An editor docked in the lower zone belongs to an [extension](extensions.md), which has no slot: nothing to activate,
bypass, automate or compare, and its state is the clip's, not a preset. What is left of the header is in the toolbar of
the Extension tab: a Functions menu with User Interface Scaling and Allow Window to be Resized.

The header has the controls of the reference's Effect Control Panel and VST Instrument Control Panel (reference manual
pp. 563-565, 982-983): Activate (the slot's `active` or the instrument's `instrumentActive`), Bypass for effects, Read
and Write automation for the slot's or instrument's existing automation lanes, the A/B settings switch and Apply Current
Settings to A and B (`plugin.compare`, `plugin.applyCompare`), the side-chain switch and Set up Side-Chain Routing while
the plug-in has side-chain inputs, the preset field with the current preset (which opens the preset browser), Load
Previous and Next Program (`plugin.stepPreset`), the Preset Management menu (`plugin.presets`, `plugin.loadPreset`,
`plugin.removePreset`, and Save Preset through `plugin-preset-save.rml` to `plugin.savePreset`), and the Functions menu:
Preset Browser, Copy and Paste Plug-in Settings (`plugin.copySettings`, `plugin.pasteSettings`), Switch and Apply A/B
Settings, Activate/Deactivate Side-Chaining, User Interface Scaling with the factors from 75% to 200%, Allow Window to
be Resized, and Switch to Generic Editor, which closes the editor and opens the rack's control panel or the instrument
panel.

The preset field names the preset the slot has, also when another client loads one, such as the preset browser that the
field itself opens: `plugin.finishPresetLoad` marks its `plugin.changed` with `effectPresetLoaded`, as its
`channel.changed` has `instrumentPresetLoaded` for a hosted instrument, and the header refreshes the field on it
(`refreshPresets`).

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

The host has frames on **Windows**, **macOS**, **X11** and **Wayland**, and an embedded VST3 editor opens in its
plug-in's frame ([plugin-hosting.md](plugin-hosting.md#vst3-editor)). While Kuhbeat runs natively on Wayland, an editor
that can opens on [Wayland](#wayland) too. The others are X11 windows on XWayland.

## Docked editors

`plugin::GuiDock`, which the proxy offers as it does `GuiCapture`, puts an open editor's frame over an area of the
desktop, so that the editor shows inside one of Kuhbeat's windows, such as an [extension](extensions.md)'s in the lower
zone. On Windows and macOS the frame can't be a child of that window: on Windows that would tie the two processes' input
queues together, and a hanging plug-in would then hang Kuhbeat. Instead it loses its title bar and borders, and whoever
docked it moves it along with the area. The area is in the desktop's own pixels, also for a host process whose windows
Windows scales. An editor that can be resized gets the area's size, another one is cut off at the area's edges. The
editor's own resize requests leave the frame as it is, until it is undocked.

There the frame stays in front of all of Kuhbeat's windows, as every frame does (below). So whoever docked it puts it off the
desktop while the window under it is minimized or another of Kuhbeat's windows covers the area (`ui::Shell::covered`,
which asks Windows or macOS for the order of the windows).

**A click into it** makes only its host process the active application, and on macOS not even that. So the window of
Kuhbeat's that it looks like a part of comes to the front with it: on Windows the host process, which may do so then, puts
that window in front of the others, and the editor keeps the keys. On macOS only an application itself can become the
active one: the engine announces the press as `extension.editorPressed`, the UI activates Kuhbeat with the window that has
the panel, and the host process gives the editor the keys again once it hears that Kuhbeat is the active application.

On macOS the area is in points, from the upper left corner of the primary monitor, as SDL has Kuhbeat's windows. The
frame is one level above Kuhbeat's windows and below the other editors' frames. While another application is active,
where those are hidden, a docked editor stays, as it looks like a part of Kuhbeat's window: the host process finds that
window in the system's list of windows and puts the frame right above it, so that the other application's windows cover
both. If no window of Kuhbeat's shows there, as when the user hides Kuhbeat, the frame is hidden too. A window on a
space that doesn't show counts as covered, so the frame doesn't come along to another space with a window of Kuhbeat's,
such as the mixer.

On X11 the frame does become a child of Kuhbeat's window, whose id comes with the area (`plugin::EditorArea::window`):
X11 ties nothing between the two processes by that. So the X server moves the editor with the window, cuts it off at the
window's edges and lets other windows cover both, whatever the window manager does.

- A frame that was a window of its own is hidden first, and docked once the window manager has put it back on the
  desktop, for which the host process waits up to half a second.
- The server destroys a window's children with it, under the plug-in's hands. So before one of Kuhbeat's windows goes,
  the UI puts the frames in it back on the desktop, hidden (`ui/x11windows.h`), where they wait for the next area or
  their end. If Kuhbeat's window goes without that, the editor closes.
- A plug-in's view takes the keyboard focus itself when the user clicks into it, or asks for it with XEmbed. A click
  elsewhere in Kuhbeat's window takes it back, since the window manager has that window as the active one all along.

On native Wayland an editor can't be docked. No application can place its windows, and a subsurface needs the connection
of the window it is in, so Kuhbeat would have to be the compositor of its plug-in host processes. That would only help
editors that draw on Wayland, which few plug-ins have. An editor then opens in a window of its own. When Kuhbeat runs
through XWayland in a Wayland session (`SDL_VIDEO_DRIVER=x11`), its editors are on X11 too and dock.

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

The panel of a built-in **instrument** is a window of Kuhbeat's, which User Interface Scaling in its Functions menu scales
with its size (`Shell::setContentScale`), by the same setting with the instrument's id (`builtin:<id>`). It also scales the
generic panel of a hosted instrument, with the plug-in's factor.

**Allow Window to be Resized** (reference manual pp. 565, 988) is a per-plugin user setting,
`plugins.allowWindowResize`, which `plugin.setAllowWindowResize` changes and the header's Functions menu toggles. While
it is on for a plugin, its host process runs the editor without per-monitor DPI awareness even when the editor would
take a scale, so an editor that takes one but doesn't draw at it is at least the right size. On Windows it gives the
editor the scale 1.0, and Windows scales the frame as a whole; on macOS and X11 the OS scales no window, so the editor
gets no scale at all (0, which the adapters refuse) and keeps the size it asks for. The setting takes effect the next
time the editor opens.

**User Interface Scaling** (reference manual p. 565) is a factor on top of the UI scale, from 0.5 to 4, for the editors
of one plug-in: `plugin.setEditorScale` keeps it in the user setting `plugins.editorScale` by plug-in id, which it takes
from a slot or is given (`plugin`), as for an extension's. Every open
editor of the plug-in gets the new scale at once (`SlotInstances::setEditorScale`), its frame takes the size it then
has, and `plugin.editorResized` follows. An open editor gets the UI scale of that moment, not one that
`plugin.openEditor` was given. An LV2 editor takes it the next time it opens. It has no effect on an editor that takes no scale: VST3 editors on macOS and Wayland,
FST editors and Audio Units, editors that leave scaling to the operating system, and those with Allow Window to be
Resized.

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
- On X11 the server keeps what the frame shows (the Composite extension, through libXcomposite, without which there are
  no pictures), so that other windows and the screen's edges don't matter. A view paints only when its connection or
  timer gets its turn on the main thread: the picture gives them theirs, for up to a second while it is all black or the
  window manager hasn't shown the frame yet.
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
  hidden while another one is, as the palettes of macOS applications are. [Docked ones](#docked-editors) stay.
- A window of Kuhbeat's in full screen has a space of its own. macOS shows another process's window there only if it can
  come to every space (`NSWindowCollectionBehaviorCanJoinAllSpaces` and `NSWindowCollectionBehaviorFullScreenAuxiliary`),
  so the frames can. They hide while the space that shows has no window of Kuhbeat's, which the host process asks the
  system for each time.
- While Kuhbeat is minimized, that is every window it shows, its frames are hidden too, docked ones as well, and come
  back as they were shown or hidden meanwhile, as on Windows. macOS tells no other process of a minimized window, so
  Kuhbeat's window system does: it keeps whether all are minimized as the state of a notification with its process id in
  the name (`platform/minimizednotice.h`, `notify(3)`), which a host process that starts later finds too. Kuhbeat posts
  it for every window that shows or goes as well, so that the frames follow when it opens the first window on a space.
- **Floating editors** make their windows themselves. The host process takes every window that appears while the plug-in
  creates or shows its editor for one of them: it floats, hides and comes back as the frames do, and gives Kuhbeat the
  keys its views don't use ([plugin-editor-keys.md](plugin-editor-keys.md#finding-them-on-macos)).
- The parent of an editor's view has its origin at the top, so that a docked editor that is higher than its area is cut
  off at the bottom.
- While the user drags a control or a frame's border, or has a menu or a dialog of the plug-in open, AppKit runs a loop
  of its own, often for seconds. A timer in it serves the engine's requests.
- Sizes are in points; macOS scales the views itself.

## X11

`editorframesx11.cpp` makes the frames on Linux. The host process loads libX11 and connects to the X server when its
first editor opens, so host processes without editors, scans and headless runs need neither. The main loop handles the
X server's events before it serves the engine's requests, 50 times a second; no loop of the system's own ever runs.

- **In front of Kuhbeat:** each frame is transient for one of Kuhbeat's windows (`WM_TRANSIENT_FOR`), so the window
  manager keeps it in front of that and minimizes it along with it, and it asks to be left off the taskbar
  (`_NET_WM_STATE_SKIP_TASKBAR`). That only needs the window's id and ties nothing between the processes. The host
  process finds the window itself: SDL names the process on each (`_NET_WM_PID`), and the window manager lists the
  windows and the active one on the root window (`_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`). When another window of
  Kuhbeat's becomes the active one, such as the mixer's, all frames follow it.
- A **floating** editor gets the same window with `guiSetTransient` each time it is shown. It doesn't follow a change
  while it shows.
- While Kuhbeat runs natively on Wayland, the X server knows none of its windows. The frames of the editors that need
  X11 are plain windows then, which other windows can cover
  ([plugin-api.md](../plugin-api.md#editors-across-processes)).
- A frame shows without taking the keyboard focus (`_NET_WM_USER_TIME` 0). When the window manager gives it the focus,
  it passes it on to a plug-in's view that selects keys. Otherwise it keeps the focus, and the keys reach Kuhbeat
  ([plugin-editor-keys.md](plugin-editor-keys.md#finding-them-on-x11)).
- **Resizing:** X11 tells a window its size after the user has changed it, so the frame can't offer only the sizes the
  editor takes: it goes to the nearest one after each step. An editor that can't be resized fixes the frame's size for
  the window manager (`WM_NORMAL_HINTS`). The sizes the engine and the plug-in asked for come back as events too, and
  aren't taken for the user's.
- **XEmbed:** a view that uses it (`_XEMBED_INFO`) is told that it is embedded, active and focused, and is shown when it
  wants to be. Other views show themselves in their parent.
- **Scale:** the frame's scale is the desktop's font resolution (`Xft.dpi`) over 96, as SDL has it for Kuhbeat's
  windows. X11 doesn't scale windows, so an editor that doesn't take a scale is small on a monitor with a high one.
- Frames of tests and headless runs are left of and above every monitor, and out of the window manager's hands
  (override-redirect). A headless run without `DISPLAY` goes on without frames; the app's editors don't open then.
- An error of the X server, e.g. about a window that has just gone, is only logged, where Xlib would end the process.

## Wayland

`waylandframes.cpp` makes the frames for editors that show on Wayland themselves. Of the plug-in formats only VST3 has
such embedded editors (`IWaylandHost` and `IWaylandFrame`, from VST 3.8 on); CLAP has floating ones there, and LV2 and
FST have none. The host process loads libwayland-client and connects to the compositor when the first editor asks.

- **Which editors:** a Wayland window can only stay in front of another Wayland window. The UI tells the engine the
  handle of the window the user was in last, which the compositor gives each of Kuhbeat's windows (xdg-foreign,
  `plugin.setEditorOwner`). While the engine has one, `plugin.openEditor` tries Wayland first, and X11 if the plug-in
  can't or its editor fails to open there. Without one Kuhbeat itself runs on X11 or on another system.
- **In front of Kuhbeat:** the engine passes the handle on with `guiSetTransient`, before an editor shows and whenever
  it changes, and the frame becomes a child of that window (`set_parent_of`). The compositor keeps it in front and
  minimizes it along with it. A floating editor gets the handle as well, but `clap_window_t` has no field for one, so a
  CLAP editor on Wayland stays a plain window.
- **One connection:** a view goes into its frame as a subsurface, which needs both in the same connection to the
  compositor. So `IWaylandHost::openWaylandConnection` gives every plug-in the host process's own connection. The
  frames' events have a queue of their own, so that a plug-in's calls never handle them, and a plug-in with a connection
  is the one to read it, as it waits for the file to become readable. What the plug-ins leave there for some turns of
  the main loop the host process reads, and handles the plug-ins' events in it too. A plug-in that breaks the protocol
  ends the connection for all editors of its host process: they close, as in a crash of the process, and can be opened
  again.
- **With or without a window:** the VST3 header has the view get the frame's surface as its parent and the connection
  from the host application. The SDK's own toolkit takes no parent, asks its frame for both instead, and shows nothing
  if it gets one, but answers that all went well. So a view that asked for neither while it was attached is attached
  once more without a parent, unless its plug-in is connected already. If it still asks for neither, the editor doesn't
  open there and goes to X11.
- **Showing:** a subsurface shows what it draws with the next commit of its parent unless it says otherwise, so the
  frame commits in each turn of the main loop.
- **No docking and no glued header:** the compositor lets no window into another process's, and tells no program where its
  windows are ([header](#header), [docked editors](#docked-editors)).
- **Title bar:** it is the compositor's (xdg-decoration). A compositor that has none for other programs, such as
  GNOME's, gets the X11 frame instead, on which it puts one.
- **Resizing:** the frame goes to the size the editor takes that is nearest to the one the user drags it to. Maximizing
  the frame, putting it on a part of the screen and taking that back count as the user's sizes too. An editor that can't
  be resized fixes the frame's size.
- **Scale:** sizes are in points, and the compositor scales what a view doesn't draw at the monitor's scale. Editors get
  no scale, as on macOS.
- **Focus and pictures:** the compositor decides whether a new frame gets the keyboard focus, and it gives a program no
  picture of a window, so `plugin.saveEditorScreenshot` fails for these editors.

## Tests

- `tests/editorframes_tests.cpp` (Windows) drives the frame of the test format's editor from outside the host process:
  its size, title, style and the view in it, resizing and closing by the user, the engine and the plug-in, the sizes it
  offers while the user drags its border, an editor that takes long to build its view, its place in front of GNUbase's
  windows but not of another application's, docked over an area and back, the editor the user activates in front of the
  others, and the engine's requests while Windows runs a message loop of its own. Also its picture, on no monitor: the size, the colors of what
  the view painted, and none of a hidden or a floating editor. Also the keys the editor doesn't use, that the frames
  hide and show with GNUbase's windows, and the frame of an editor that takes a scale, on a monitor with another one
  too, and of one that refuses, also when the editor makes its view in `guiCreate`. Also where its frame is on the
  desktop and that a move reaches the host's `HostGui`, and Allow Window to be Resized running an editor that takes a
  scale without per-monitor DPI awareness.
- `tests/mcptools_tests.cpp` takes the picture through MCP, as image content and as a file, right after asking for the
  editor, and checks why there is none of a closed or floating one.
- `tests/au_adapter_tests.mm` (macOS) opens the frame of an Audio Unit's view in a host process and checks its size, a
  resize by the engine, its picture and that it goes with the editor. Also a frame docked over an area and back: its
  size, style, level and keyboard focus, the place of an editor that is too high, and, with windows left of every
  monitor, that it is right above the window of the engine's process there, also after a move, and hidden without it.
  Also that frames, a docked one too, hide while Kuhbeat is minimized, also in a host process that starts then, where a
  frame says it is and that it hears clicks, and that it can show over a window in full screen; that frames show once
  Kuhbeat has a window on the space that shows; and the windows of a floating editor, which float, hide with Kuhbeat's
  and pass on their keys, until the editor goes. How the frames follow a change of the active
  application or of the space, full screen itself and the user's dragging have no test.
- `tests/windowloops_macos_tests.mm` minimizes, restores, closes and opens Kuhbeat's windows and checks what the host
  processes hear.
- `tests/macwindows_tests.mm` (macOS) checks which window covers an area of another one, and that a header floats on
  every space, goes away while another application is the active one and comes back.
- `tests/editorframesx11_tests.cpp` (Linux) runs an X server of its own for each test (Xvfb, without which they skip,
  unless `GNUBASE_REQUIRE_XVFB` is 1, as in CI) and plays the window manager: a frame's size, title, view and hints,
  the sizes the window manager may give it, its scale, the window it is transient for and how it follows the active one,
  resizing and closing by the user, the engine and the plug-in, the keys the view doesn't use, the focus, XEmbed, the
  picture on no monitor and of a frame that the window manager shows late, a floating editor's owner, a frame docked in
  a window of Kuhbeat's, moved, in another one and back on the desktop, also one that a window manager has, the frame
  after its window went, the keyboard focus that Kuhbeat takes back, and embedded CLAP,
  LV2 and VST3 editors. Also where a frame is, with the window manager's borders, and clicks into it, docked or not.
  `tests/fst_adapter_tests.cpp` has an FST editor in such a frame. What real window managers do with the hints has no
  test. KWin 6 was checked by hand, with the
  frames on X11 and on Wayland: it keeps them in front of Kuhbeat's window, minimizes and restores them with it, moves
  them on to the mixer's window and back, and follows their size hints. On X11 a new frame leaves Kuhbeat the keyboard
  focus; on Wayland KWin gives it the focus. The header on X11 sits on the title bar KWin gives the frame, follows it, and
  comes in front of it for a menu; on Wayland it is a window of its own that grows for one.
- `tests/editorframeswayland_tests.cpp` (Linux) runs a compositor of its own (`tests/wayland/compositor.h`) with a VST3
  editor that draws there: the frame's size, title bar and view, the window it stays in front of and how it follows
  another one, resizing, maximizing and closing by the user, the engine and the plug-in, the fixed size of an editor
  that can't be resized, views that take no window or are connected already, one that draws at each frame, hiding and
  showing, the end of the connection, and no frame without a title bar. `tests/vst3_editor_tests.cpp` has a view that
  shows nothing on Wayland. `tests/pluginslots_tests.cpp` checks which window system an editor opens on and the way back
  to X11, `tests/wayland_tests.cpp` that Kuhbeat's windows have handles and a header belongs to one of them, `tests/plugincommands_tests.cpp`
  `plugin.setEditorOwner`, and `tests/inserts_ui_tests.cpp` that the UI sends it.
- `tests/clap_adapter_tests.cpp` checks the adapter's embedded editors.
- `tests/vst3_editor_tests.cpp` (Windows) opens a VST3 editor in its host process's frame: the frame's size, the view's
  resize request that resizes it, hiding and showing, and closing that destroys the frame.
- `tests/inserts_ui_tests.cpp` checks the edit button, a click on the slot, Switch to Generic Editor in its menu, opening
  an effect's editor when it is added, Hide and Close All Plug-in Windows for hosted editors, and the key commands for
  `plugin.editorKey` events. It also drives the editor header, on Linux with a frame on an X server of the test's own
  (`tests/testutils/editorframe.h`): its window above the frame at the frame's width, following its size and a move
  (not on macOS, where a test can't move another process's window), a window with a title bar where none can be glued,
  Activate, Bypass, the A/B switch, Previous and Next Program, the Preset Management menu loading,
  saving and removing presets, the field naming a preset that another client loads, the Functions menu's Allow Window to
  be Resized, a menu that grows the window and is closed by a press outside it, a move that leaves it open, a press in
  the editor's frame, hiding and showing with the editor, and closing; the side-chain switch and routing panel; the
  instrument header of a hosted instrument (no bypass, the instrument's active switch); and a pseudo-localization audit
  of the header, its menus and the preset save dialog.
- `tests/instrumentrack_ui_tests.cpp` checks the instrument rack's and inspector's Edit Instrument opening a hosted
  instrument's own editor, also showing it again when Window > Hide Plug-in Windows hid it, and User Interface Scaling of
  an instrument's panels.
- `tests/extensions_tests.cpp` checks that a click into an extension's editor is announced and the settings of its
  plug-in, and `tests/extensions_ui_tests.cpp` the Functions menu of the Extension tab. Bringing Kuhbeat to the front with
  a click while another application is the active one has a test on Windows, for the order of the windows
  (`tests/editorframes_tests.cpp`), and none on macOS.
- `tests/pluginhost_tests.cpp` checks `plugin.setEditorShown`, the frame field of `plugin.editorOpened` on Windows, and
  that work a plug-in posts to its main thread runs without an editor, on Windows and macOS. On Windows the test format
  refuses to load a plug-in file before COM is initialized, in scan hosts too.
- `tests/plugincommands_tests.cpp` checks that `plugin.setAllowWindowResize` keeps the setting per plugin id in
  `plugins.allowWindowResize`.
- `tests/pluginslots_tests.cpp` checks the factor of `plugin.setEditorScale`: the setting, the scale an editor opens
  with, and the one that open editors of the plug-in get at once. `tests/editorframes_tests.cpp` and
  `tests/editorframesx11_tests.cpp` check that a frame that shows follows the new size, and `tests/inserts_ui_tests.cpp`
  the header's menu.

## Not yet

- User Interface Scaling for Kuhbeat's own effects: their control panels are part of the Inserts rack, not windows, and
  follow the UI scale alone.
- On Wayland: the keys an editor didn't use. VST3 has the host ask the view about each key (`IPlugView::onKeyDown`), but
  whether the views there are on Wayland read the keyboard themselves too, and would get every key twice, needs such
  plug-ins to try.
- On Wayland: a title bar of the frame's own for compositors that put none on other programs' windows. They get X11
  frames. libdecor, which SDL uses for Kuhbeat's windows, loads GTK 3 into the process, which ends one with a GTK 2
  plug-in, so the host process would have to draw the bar itself.
- Docked frames on X11 (#185).
- On macOS 14 and later, whether Kuhbeat comes to the front with a click into a docked editor, and the editors over
  Kuhbeat's window in full screen: both were written by Apple's documentation and not tried there.

The protocols don't allow these:

- On Wayland: pictures of an editor, docked frames, a header glued to the frame, and staying in front of Kuhbeat for
  floating CLAP editors, whose format can't pass a handle.
- On X11: the keys a floating editor didn't use. A window gets its keys because its program selects them, which says
  nothing of what the program did with one, and toolkits select the keys of every window.
