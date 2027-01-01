# UI automation

MCP clients, UI tests ([ui-tests.md](ui-tests.md)) and Lua ([ui-lua.md](ui-lua.md)) read GNUbase's UI back and drive it
as a user would (#58): its windows and documents, the DOM with each element's box, screenshots of windows or single
elements, and mouse and keyboard input. [mcp.md](../mcp.md#ui-tools) is the guide for agents.

- **Interface.** `ui::Automation` (`src/ui/automation.h`) does the work, on the UI thread. It reads windows, documents
  and elements as JSON and gives input to a window's RmlUi context, the way `SdlWindowSystem` delivers the user's, so
  documents can't tell it from real input. It needs only the shell, so the tests run it on the fake shell
  (`tests/uitools_tests.cpp`) as well as on real windows (`tests/window_tests.cpp`).
- **Threads.** `ui::onUiThread` runs work from another thread on the UI thread through `Shell::postQuietly` and waits
  for its result, at most 10 seconds for an MCP tool, e.g. while the UI thread loads a project. The work captures what
  it uses by value, since it may still run after the caller gave up. When the shell quits, work it hasn't run yet is
  dropped, and whoever waits for it gets an error at once.
- **Drawing.** Other posted work draws every window, but automation's draws only what it asks for (#745): reads
  (`ui_windows`, `ui_dom`, `ui_accessibility`, `ui_screenshot`, `ui_wait`) draw no window, since a screenshot draws offscreen, and input
  draws the window it goes to, as the window system's input does. What the input then changes elsewhere draws as it
  does for the user's: engine results and events, other posted work and file dialog answers draw every window. So a
  test can read a window through MCP and check that it stays idle.
- **MCP tools.** `app::addUiTools` adds `ui_windows`, `ui_dom`, `ui_accessibility` and `ui_accessibility_action`, a
  screen reader's view of a window and what it can do ([accessibility.md](accessibility.md#the-accessibility-tree)),
  `ui_screenshot`, `ui_wait`, `ui_move`, `ui_click`,
  `ui_drag`, `ui_drop`, `ui_wheel`, `ui_key`, `ui_text`, `ui_close`, which asks to close a window or to quit as the
  OS does, `ui_window`, which activates, minimizes or restores a window as the Windows dialog does
  ([workspaces.md](workspaces.md)) or takes its keyboard focus away (`deactivate`, `KeyPress::focusLost`, #2143),
  `ui_menu_bar`, which lists the menus in macOS's system menu bar and chooses an item, since no selector reaches them
  there ([main-menu.md](main-menu.md), #443),
  and `ui_file_dialog`, which answers file dialogs (`Shell::answerFileDialog`), to the MCP server; the windowed app
  serves them with `--mcp-http`, next to the engine's tools and `script_run`. Headless GNUbase has no UI and no UI tools. A screenshot comes back as MCP image content, a PNG: a tool returns the
  PNG as `Json::binary`, which `mcp::Server` sends as an image. PNG encoding runs on the server's thread.
  `app::addUiFunctions` adds the same tools to the UI's Lua as `gnubase.ui.click` and so on, from the same list
  ([ui-lua.md](ui-lua.md)).
- **Coordinates.** Everything is in the window's pixels, as in its screenshots: an element's box, the points that
  mouse tools take, the window's size. A window's dp ratio (its monitor's scale times the UI scale, #53) converts to dp.
- **The DOM.** An element has its tag, id, classes, other attributes, a form control's value, a drop-down list's
  `options` (each its `value`, `text`, whether it's `selected` and `userData` when the option is marked
  `data-i18n-user`, as RmlUi keeps them outside the DOM), its active
  pseudo-classes (`hover`, `focus`, `checked`, `disabled`, ...), whether it's visible (not `display: none` or
  `visibility: hidden`, nor inside such an element, and not empty) and its border box. Text is a child `{"text": ...}`
  with white space collapsed; an element whose children are left out by the depth has its text instead. A selector
  matches in every document of the window, the documents themselves included, in document order.
- **Input.** A click moves the mouse to the centre of the element, or to the point, and presses and releases the button;
  an element whose centre its scrolling containers hide is scrolled into view first, just far enough, as a user would
  scroll to it (#1781), so the click lands on it rather than on what is in its place; this goes for every input that
  aims at an element (move, click, press, release, drag, wheel, drop). After scrolling, the centre must be inside both
  its clipping region and the window, excluding their far edges, as RmlUi's hit test does; otherwise the call fails
  before sending input, with an error naming the selector (#1810). This includes targets cut off by `overflow: hidden`,
  oversized elements whose centres remain clipped, and elements outside the window without a scrolling container. Each
  input updates the window first, aims at the element as it is after that update and sends the input with nothing in
  between, so an element that moves in that update (a submenu moving to the side where it fits) gets the input where it
  is now (#2063). A drag takes both its ends where they are once both are scrolled into view, so scrolling to the end
  can't move the start from under the mouse, and fails when they can't both be in view, e.g. two items of a list further
  apart than it shows. A start that can't be shown on its own fails with the same hidden-centre error as a click,
  without blaming the other end. A failed drag leaves any containers it scrolled at their last attempted positions
  (#1813); a double click is two clicks, which RmlUi recognises by their timing, with the UI updated between them as
  frames would be, so a first click that opens a field leaves the second to the field. RmlUi's clock stands still for
  them, so they are one double click however long those frames take in a slow build or on a busy machine; elements that
  time double clicks of their own (the marker, signature and transposition tracks) do so on that clock too. A clock that
  a test froze stays frozen. RmlUi's hit test gives a mouse pixel to the element that covers the pixel's centre, so a
  pixel row where two elements meet belongs to the one that covers more of it, and the far edges of a box, of a clipping
  region and of the window are outside; a click aims at the middle of the element's own pixels (#864), and a file drop
  and the element a drop reports take the same pixel. A drag presses at the start, moves RmlUi's clock on by a second
  (so presses that become drags after a delay do), then moves in eight steps and releases at the end, so RmlUi sends
  `dragstart`, `drag` and `dragdrop`. The clock stays there, so neither a click nor another drag right after a drag is a
  double click. A press and a release can also come on their own (`Automation::press` and `release`, `ui_click`'s
  `action` `down` and `up`): the button stays down in between, while moves and other calls run, e.g. a settings change
  halfway through a drag, and time passes as it does between the calls. The window remembers which buttons are held in
  it (`Window::heldButtons`), for the MCP tools and Lua alike, and `ui_windows` lists them, so a button that a client
  left held when it failed mid-drag can be found and let go. It's held until it goes up in the window, by the automation
  or by the user's own mouse. There is one mouse, and the OS sends a button's release to the window that got its press:
  a button held in one window can't be pressed, released, clicked or dragged in another, and the call fails before any
  input, naming the window that holds it (#827). Wheel turns are in lines, positive to the right and down. A file drop
  hands files to the element under the target as the window system hands the user's drops from the OS's file manager
  (`ui::dropFiles`: a `filedrop` event with the files, their count and the point), e.g. audio files on the event display
  to import them. Clicks, presses, moves, drags and wheel turns can hold modifiers, e.g. Shift for a fine drag. Keys are
  pressed and released with modifiers; they don't type text, which `ui_text` sends as text input, as the OS's text input
  does after a key press. The app gets text only while the window's text input is on, which it is while a text field has
  the focus, so `ui_text` fails while it is off and types nothing, naming the element with the focus: a test can't pass
  by typing into an element that a user can't type into (#2863). The characters aren't checked: a test can send control
  characters that a keyboard never sends as text. `ui_text` asks the window system (`WindowSystem::textInputActive`),
  which in the app, and in UI tests with SDL windows, is SDL's own state; tests with the fake window system have it from
  the same RmlUi text input handler calls. A key that no element uses runs its key command, as the user's does
  ([key-commands.md](key-commands.md)). Each input tool answers with the element under the mouse or with the focus, so a
  client sees what it hit. After each input, outside the shell's steps, the shell's input handler runs
  (`Shell::inputHandled`): the app updates its main menu's items there, so the DOM that `ui_dom` reads next shows what
  the input changed ([main-menu.md](main-menu.md)). It runs once per input, after the input's listeners;
  `tests/mainmenu_tests.cpp` checks that for every input.
- **Closing and quitting.** The window system's requests come from outside RmlUi, so input can't make them: `ui_close`
  asks to close a window as its title bar's close button or Alt+F4 does (`Shell::requestClose`): a panel's own window
  docks the panel again ([docking.md](docking.md)), and the main window asks to quit. With `quit` it asks to quit as the
  OS does (`Shell::requestQuit`): the macOS app menu's and the Dock's Quit, SDL's quit request after the last window
  closed. Both ask the unsaved changes question first ([project-files.md](project-files.md)), while SIGINT and SIGTERM
  auto save and quit without asking. The request is posted and runs in the UI's next step, as the OS's arrive, so that
  it doesn't close a window under the event handler that asked; `ui_wait` then waits for what it opens. Lua's
  `gnubase.ui.wait` steps the UI itself, so a script that closes its own window and then waits runs on without it.
- **Waiting.** `ui_wait` asks the UI thread every 20 ms whether an element that a selector matches is visible (with a
  given text), or that none is, for at most 60 seconds.
- **Tests.** `tests/uiapp_tests.cpp` checks in the app's UI that the reading tools draw neither the main window nor a
  mixer window, and that a move in the mixer window draws it and not the main window; `tests/shell_tests.cpp` that
  quietly posted work draws only the windows it asks for. `tests/uitools_tests.cpp` checks scrolling targets into view,
  rejecting hidden centres without sending input, including centres on the far edge of the window or of a clipping
  region, a box with edges on half pixels getting the pixel whose centre it covers, errors for unshowable drag starts
  and the scroll position left by a failed drag, that a drag moves the clock on by a second and leaves it there, and
  that a button held in one window is listed, refused in the other and let go by what lets it go.
  `tests/widgets_tests.cpp` checks that a click, a move and a drop right after a submenu moved to the side where it fits
  land on its item (#2063). `tests/window_tests.cpp` checks automation on real windows.
