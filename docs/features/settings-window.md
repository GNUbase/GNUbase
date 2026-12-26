# Settings window

The preferences, key commands, project setup, audio connections and studio setup in one window with a search over all
of them, which stays open while the user works (#1868). The reference has these as dialogs of their own, most of them
modal; the window shows the same content. Its documents are `resources/ui/settings.rml` for the search and the
categories, and the dialogs' own documents beside it; the code is `src/app/appsettings.cpp` (`app::AppUi`).

- **Opening it.** The menu items and the commands of before open the window on their category:
  `window.preferences`, `window.keyCommands`, `window.projectSetup` (Shift+S), `window.audioConnections` (F4)
  and `window.studioSetup`. `window.settings`, without a default key, opens it on the category it showed last. There is one
  window: opening it again brings it to the front.
- **Categories.** Each is the dialog's document ([preferences.md](preferences.md), [key-commands.md](key-commands.md),
  [project-setup.md](project-setup.md), [routing.md](routing.md), [studio-setup.md](studio-setup.md)), loaded when it
  first shows or the search first needs it, and hidden while another one shows. In the window it has the class
  `embedded-dialog` (`ui::g_embeddedDialogClass`): `resources/styles/base.rcss` lets the `<dialog>` fill the room beside
  the categories and hides its title and what has the class `dialog-only`, such as OK and Cancel.
- **Changes apply at once**, through the same engine commands as the dialogs' Apply. `app::AppUi` hears of what the user
  does in a category's document (a control changed, a click, a key, a text field left) and sends the document the event
  `applychanges` in the shell's next step; its Lua (`Preferences.applyChanges` and so on) sends what differs from what
  the engine has, if anything does. What a question asks about first (`gnubase.ui.confirm`), such as Remove Key Command
  or modifier keys that another action has, applies once it is confirmed. Text applies with Return, or when its field loses the focus, its category is
  left or the window closes, not while it is typed. What the engine refuses, or a number that isn't one, shows in the
  message line and nothing changes. Each change of the project setup is an undo step of its own.
- **Studio Setup keeps Apply.** Choosing another audio driver, sample rate or buffer size opens the audio device again,
  which interrupts playback and recording, and settings that belong together would each do so. It reads the devices again
  whenever its category shows. Learn on its remote pages ends when another category shows (the event `categoryleft`).
- **Changes from elsewhere** show in the window: the preferences and key commands follow `settings.changed`, the project
  setup `project.changed`, and the audio connections the bus, track, channel and cue events. Only controls whose setting
  changed change, so text being typed in another field stays; the preferences' pages that show one setting as a whole
  (tool modifiers, MIDI filter, meter colors) are built again. Another project (`project.reset`) fills the project setup
  anew, without what was typed or refused for the old one. The studio setup follows `audio.changed`,
  `audio.portsChanged` and `midi.changed` while it shows: it builds the pages that changed again and puts back what the
  user changed on them and hasn't applied, though a field being typed into loses the focus. When another device plays,
  the changes to the old one's settings go. On the Generic Remote page only the lists of ports are built again. While it
  sends its own changes with Apply or reads the devices, it only notes that something changed, and reads that again once
  it is done.
- **Not modal.** Key commands run while the window has the focus, except the keys its controls use, and the project can
  be edited while it is open.
- **Search.** Typing into the search field lists the settings of every category whose text contains it, whatever its
  case (`ui::lowerCase`), each with its category and page, highlights them (`.search-match`) and shows the first one's
  page; choosing another shows that one. It finds the labels and sections of the preferences, the project setup and the
  studio setup, their pages and ports, the key commands (the one shown is selected, so that keys can be assigned to it at
  once), and the audio connections' pages and the busses of the page shown. An empty field brings the categories back.
  It looks at the documents' elements (`Category::found`), so a setting added to a dialog is found without further code.
- **Keyboard.** The window opens with the focus in the search field; Tab goes on to the categories or results, Return
  there into the category shown, and Escape there back to the search field. Escape doesn't close the window.
- **Workspaces.** `ui.layout` keeps under `windows`, `settings`, whether the window is open, its bounds, and as `page`
  (`Docking::windowPage`) its category with the page chosen in it, such as `preferences/midi-filter`, so workspaces and
  the next opening bring them back ([workspaces.md](workspaces.md)).
- **As dialogs.** `dialog.preferences`, `dialog.keyCommands`, `dialog.projectSetup`, `dialog.audioConnections` and
  `dialog.studioSetup` open a category as a modal dialog, as the reference does, whose changes wait for Apply or OK. They
  have no default keys. The project setup that opens after creating a project
  (`project.runSetupOnCreateNewProject`) is this one. There is one of each document: a category open as a dialog comes
  to the front instead of showing in the window, and the other way round.

Everything the window changes goes through engine commands (`settings.set`, `project.set`, `bus.*`, `audio.*` and so on),
so MCP clients and scripts change the same settings without it; the commands above open it through `ui_command` and
`gnubase.ui.command`.

`tests/settingswindow_ui_tests.cpp`: the commands and the categories, changes that apply at once and refused ones, the
meter color handles, questions confirmed, cancelled and left open, preset messages, text typed last kept when the window
closes, changes from another client and undo, another project, devices and ports changed elsewhere, Learn that ends with
its category, the project playing and edited while it is open, the search on every page, every preference, key command and project setting in the window, the keyboard, the
dialogs, `ui.layout` and a workspace, and the string table in pseudo mode.
