# Context help

The help panel tells what the element under the mouse does: its name, what it does, the keys of its command as they are
assigned now, and a link to the docs (#1869). The reference has no such panel (its Help menu opens the manual), so this
is GNUbase's own. The code is `ui::ContextHelp` and `ui::HelpPanel` (`src/ui/helppanel.h`); `app::AppUi` gives the
docking system the panel.

- **Opening it.** The UI command `window.help` (Help > Context Help; no default keys, the key commands dialog gives it
  some) shows the panel as the left zone's active tab, with the zone shown, and hides it again while it shows. The menu
  item is in the project window's Help menu, the menu bar's last title (`help-menu`, labelled `menu.help`). Its tab
  starts hidden (`Panel::hidden`), so a new layout has no Help tab until the command shows it; the layout keeps that the
  user showed it. The panel is an ordinary [docking](docking.md) panel, so it can also open in a window of its own (Open
  in Separate Window in the tab menu): it follows the mouse in the project window and in every other window all the
  same. Which tab is active, hidden or floating is part of the layout (`ui.layout`), so a [workspace](workspaces.md)
  saves it.
- **What it shows.** Until the mouse has been over an element with help, a message says so. Then the panel shows the
  name, in bold; the description; Key command with the keys, or "none assigned" if the command has none, only for an
  element that runs a command; and Read more in the docs, only if the element has a page. The panel keeps what it shows
  while the mouse is over the panel itself and over elements that have nothing to show: one with only a name counts,
  such as the panel's own tab, so its link can be reached. In a window of its own, the whole document of that window,
  its Dock toolbar and empty space included, counts as the panel.
- **Where the texts come from.** `ui::helpFor` looks at the element under the mouse and then at the elements around it,
  nearest first, and takes from each what the closer ones lack:

  | Attribute | What it gives |
  |---|---|
  | `title` | The name: the tooltip (`data-i18n-title`). |
  | its text | The name of a `button`, `menuitem`, `option` or `tab` without a title: its label, without the keys a menu item shows and without the items of its submenu. |
  | `help` | The description (`data-i18n-help="help.menuBar"` supplies it from the string table). A menu, a submenu's item, a toolbar section or a whole document describes all its items that say nothing of their own, so one text covers e.g. all snap types, or the controls of a dialog (`<body data-i18n-help="help.dialog.addTrack">`). |
  | `command`, `parameters` | A menu item's command and parameters. Its description (the UI's or the engine's command registry, `KeyCommands::description`) is the description where no `help` is nearer, and the keys are those bound now (`KeyCommands::keysFor`), with the user's key commands, not the defaults. An item that passes `parameters` runs a generic command such as `transport.set` with a meaning of its own, which the command's description doesn't give: it takes the nearest `help`, for instance its submenu's, and an item without one has a `help` of its own (Lock Record). |
  | `help-command` | The same for any other element that runs a command, such as a button whose `onclick` calls it. |
  | `tool`, `nudge`, `control`, `time`, `field`, `toggle` | The command the attribute implies, as for tooltips (`KeyCommands::impliedCommand`): `tool="split"` is `tool.split`, a nudge button's `nudge` is its command, and `toggle="left"` is `window.leftZone`. Its description and keys are the command's, as for `command`. |
  | `help-link` | A file of `docs/features`, e.g. `docking.md`, that the link opens on GitHub with the OS. |

  An element none of them describes shows nothing new. Texts that C++ sets on elements it makes, such as the track
  list's rows, need a `title` or a `help` attribute there.
- **Following the mouse.** `ContextHelp::watch` puts a listener for `mouseover` on the root element of a window's
  context, in the capture phase, so that it sees every document of the window, also those opened later; `AppUi` watches
  each window as the shell updates it. The help follows the element under the mouse the moment RmlUi says the mouse
  came over it.
- **Through the automation API.** The panel is DOM like the rest of the UI: `ui_move` over an element and `ui_dom` on
  `.help-panel` (`.help-name`, `.help-description`, `.help-keys`, `.help-link`) read the help for it; `ui::helpFor`
  does so in C++ tests. The `ui_dom` of the window with the panel in a window of its own shows the same.
- **Coverage.** Every document of `resources/ui` has a `help` on its `<body>`, so that the controls of a dialog say what
  the dialog does when they have nothing of their own, except two: `project.rml` has texts per item (its menus, toolbar
  and clickable status fields), and `transport.rml` is a fragment that `app::AppUi` fills into other documents, so it
  has one `help` per section, which the buttons that pass parameters (Punch In, Cycle, Record and the others) take.
  Controls that C++ makes set their `help` where they are made, localized from the table where their RML says
  `data-i18n-help`: the track list's rows, its track controls and its automation rows (`help.trackList.*` and
  `help.trackControl.*`), the inspector's sections and pop-up menus (`help.inspector.*`), the mixer's strip sections and
  buttons (`help.mixer.*` and `help.trackControl.*`), and the editors' toolbar sections, info lines and pop-up menus
  (`help.keyEditor.*`, `help.audioPartEditor.*`, `help.listEditor.*` and `help.midiEditor.*`). The dialogs' controls
  have help texts of their own, and a `title` where that gives their name, in the project, file, pool, transport and
  preset dialogs whose controls are in their RML (`help.dialog.*.*`): Add Rack Instrument, New Workspace, Save Template,
  Remove Tracks, Remove from Pool, Rename Version, Bounce Selection, Bounce Extension, Confirm, Unsaved Changes, Lock
  Record, Prepare Archive, Replace File, Delete Template, Empty Trash, Clean Up Media Folders, Revert, VCA Fader
  Automation, Shared Copies, Insert Tempo, Insert Signature, Calculate Tempo, Freeze and Unfreeze Channel Options, Map
  to Chord Track, the preset name dialogs, Add Configuration, Plugin Failed, Project Error, Load Warnings, Statistics
  and the backup and render progress dialogs. A dialog that is opened for a second purpose sets the help and title of
  its controls for it from the string table where it changes the dialog's title: Save Template when it renames a
  template or a project file, Save Preset when it renames a quick control preset or saves a plug-in's default preset or
  an FX chain preset, and Add Configuration when it renames a configuration. Texts that both uses share, such as Delete
  Template's when it deletes a project file, hold for both. The other dialogs still use their document-wide help, and so
  do controls that Lua adds to a dialog.
- **Tests:** `tests/helppanel_tests.cpp` moves the mouse over a toolbar button and a menu item and reads the panel:
  name, description, keys as assigned (also after a new binding) and "none assigned", including the tool and the zone
  toggle's implied commands; the panel keeps what it shows while the mouse is in it or crosses its tab, and its link
  opens the page through the app's open-URL hook; the panel in a window of its own follows the mouse in the project
  window and keeps the control's help and link while the mouse crosses its Dock button and empty space; `window.help`
  shows and hides the panel, and the menu bar ends with the Help menu holding its item; the C++-built panels and strips
  have help texts, read with `ui::helpFor` on the track list's rows and controls, the inspector's sections, the mixer
  window's strips, and the key editor window's toolbar sections, buttons and pop-up menus; an item that passes
  parameters shows the help of its submenu and not its command's description; every button, menu item, field and
  clickable element of every document of `resources/ui`, loaded into a window of its own (a fragment into the body of
  one, as `AppUi` does), has a description from `help` or from a command that the registry describes; every control of
  the dialogs with help of their own is named and has a description other than their dialog's; and every `help-link`
  names a page of `docs/features`. The tests that open a dialog for a second use check the help and title its controls
  get for it: the start screen's Rename Template, Rename Project, Delete Template and Delete Project in
  `tests/projectfiles_tests.cpp`, Rename Preset in `tests/quickcontrols_ui_tests.cpp`, Rename Configuration in
  `tests/trackvisibility_ui_tests.cpp`, and Save Preset for a plug-in, its default preset and an FX chain in
  `tests/inserts_ui_tests.cpp`. `tests/localization_tests.cpp` checks that every `data-i18n-help` text exists.
