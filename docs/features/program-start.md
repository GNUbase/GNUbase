# Program start: console, icon and the focusing click

What Kuhbeat looks like to the operating system: how it starts (#3178), its icon (#3176), and the click that brings one
of its windows to the front (#3173).

## The console on Windows (#3178)

`gnubase` is a console program on Windows. A terminal therefore waits for it, shows what it prints and gets its exit
code, Ctrl+C reaches it, and its standard input and output can be pipes or files. But Windows opens a console window
for a console program that something other than a terminal starts, such as a double click or a shortcut. Kuhbeat shows
none unless it has something to print there:

| Start | Console |
|---|---|
| Double click, shortcut, a file opened with Kuhbeat | none |
| The same with `--headless` or `--mcp-http`, which print what the user needs, e.g. the access token | its own |
| The same with standard output going into a pipe or a file, as MCP clients start it | none |
| From a terminal, or from a program with a console | that one, as for every console program |
| By a program that asks for no console (`DETACHED_PROCESS`, `CREATE_NO_WINDOW`) | no window |

- **Windows 11 24H2 and later** opens no console by itself: the executable's manifest (`src/app/gnubase.manifest`) sets
  `consoleAllocationPolicy` to `detached`. For a run that prints, `platform::settleConsole` (`src/platform/console.h`)
  opens the one that whoever started it asked for (`AllocConsoleWithOptions`).
- **An older Windows** doesn't know that policy and opens the window. `settleConsole`, called right after the command
  line is read, closes it if Kuhbeat is the only process on it, so it shows only for a moment. The C runtime's standard
  streams go to the null device before that, as the console's handles close with it.
- The log says which it was (`Console: yes` or `none`), and has what a start without a console can't print.

The other ways were worse. A program for the Windows subsystem that attaches to its parent's console loses the
terminal: the shell doesn't wait for it, so its output comes after the next prompt, it competes with the shell for the
keyboard, and the exit code is lost. A small console program next to a windowed one is a second executable that every
script, test and MCP client would have to choose between, and that has to pass on streams, signals and exit codes.

Plug-in hosts, scans and `gnubase-crashdump` start without a console window (`platform::ChildProcess`), whether or not
Kuhbeat has one.

## The program icon (#3176)

The artwork is `art/icon/programicon.png`. `python tools/icon/generate.py` makes the files in `resources/icon/` from it
(Git LFS); run it again when the artwork changes, and commit both.

- **Windows:** `gnubase.ico`, with sizes from 16 to 256 pixels, is the executable's icon (`src/app/gnubase.rc`). SDL
  registers its window class with the executable's first icon, so every window, the taskbar and the Alt+Tab switcher
  show it, each in the size that fits the monitor's scale.
- **Linux and macOS:** `ui::SdlWindowSystem::loadIcon` reads `gnubase.png` before the first window opens, and every
  window gets it when it is created. X11 shows it in title bars, the taskbar and the switcher; macOS as the Dock icon
  while Kuhbeat runs. On Wayland it shows where the compositor has the protocol for window icons (xdg-toplevel-icon);
  elsewhere the desktop takes the icon from the desktop entry whose `StartupWMClass` is the windows' application id,
  `gnubase`, as the one of the Linux packages is (`packaging/obs/kuhbeat.desktop`).
- There is no macOS application bundle yet, so the executable itself has no icon in the Finder. A bundle needs an
  `.icns` file from the same script.
- The frames of plug-in editors are tool windows, which have no icon and are not in the taskbar or the switcher.

## The click that focuses a window (#3173)

A click on a Kuhbeat window that doesn't have the focus gives it the focus and also acts on what is under the mouse, so
a fader in the mixer window follows the mouse with the first press.

- SDL throws that click away on every platform unless `SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH` is set: on Windows it ignores
  the buttons that are down when the window becomes the active one, until they go up. `ui::SdlWindowSystem` sets the
  hint, which covers every window Kuhbeat opens. The button then arrives once, after the focus and the mouse's position.
- A button goes down at the position in its own event: the document gets the mouse there first. Otherwise a press in a
  window that saw no motion, such as a right click on a window in the back on macOS, would act on what the mouse was
  over last, and a drag would start there.
- A click outside an open menu closes the menu, also when it is the one that brings the window back to the front. A
  modal dialog keeps the clicks on what is behind it in its window, as before.
- **Plug-in editors** are windows of the plug-in host processes, without SDL. On Windows their frames pass the click on
  to the plug-in's view (`WM_MOUSEACTIVATE` answers `MA_ACTIVATE`), unless the plug-in itself refuses it. On macOS
  AppKit gives a view that click only if it asks for it, which few do, so the frame takes the keys first, and the click
  arrives as any other (`GNUbaseEditorPanel` in `src/pluginhost/editorframes.mm`). A floating editor is the plug-in's own
  window and does what the plug-in does.

## Tests

- `tests/programstart_tests.cpp` starts the real executable as Windows Explorer, a terminal, an MCP client and a program
  without a console do, and checks its console, output and exit code; a helper without the manifest stands for an older
  Windows. It also reads the icon's sizes from the executable and checks that SDL's windows get an icon.
- `tests/window_tests.cpp` checks that a press acts once, at its own position, in a window that just got the focus, and
  that SDL is told to pass it on. That Windows activates the window needs the user's desktop, so no test does it.
- `tests/editorframes_tests.cpp` checks the answer of a plug-in editor's frame and its view on Windows. The frames on
  macOS have no test for it.
