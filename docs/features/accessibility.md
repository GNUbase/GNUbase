# Accessibility

GNUbase's accessibility baseline (#60): the core dialogs work with the keyboard alone, the control with the keyboard
focus shows it in every theme, the UI scales, a high contrast theme is one setting away, and a spike on screen readers
says how each OS can get to the UI. Everything here is reachable through the engine API and MCP like the rest of the
UI: keys through MCP's `ui_key` (`ui::Automation::key`), the theme and the scale through `settings.set`.

## Keyboard

- **Dialogs.** Tab and Shift+Tab move the focus between a dialog's controls in document order, around the ends; a
  dialog is a modal document of its own, so the focus stays in it. Buttons, text fields, check boxes, radio buttons,
  drop-down lists, knobs, faders, sliders, list views and value fields take the focus (`tab-index: auto` in
  `resources/styles/base.rcss`); disabled ones don't. The buttons of docking and panel windows are for
  the mouse ([widgets.md](widgets.md)). A dialog opens with the focus on its `autofocus` control, such as Save as
  Template's name field, or else on the document, so that the first Tab goes to its first control.
- **Keys on the focused control.** Space and Enter click a button and Space toggles a check box (RmlUi). A drop-down
  list opens and closes with Enter, its arrows step through the options while it is open, and Escape closes it without
  choosing. The arrow keys move a list view's selection and step knobs, faders, sliders and value fields; Enter edits a
  value field as text, Enter again takes the number ([widgets.md](widgets.md)). A value field with `autofocus` in a
  dialog, such as Repeat Events' count, is the dialog's main field instead: it is edited when it gets the focus, and
  Enter takes the number and clicks OK.
- **Enter and Escape.** Enter clicks the dialog's primary button from a text field, the main value field, a check box
  or a list, but a focused button clicks itself, so Enter on Cancel cancels. Escape closes an open drop-down list or
  menu first, then the dialog with the result `cancel` (`ui::Dialog` in `src/ui/popupwidgets.cpp`). The start screen
  has no primary button: Enter on its Templates or Recent list does what the list's button does, as a double click on
  a row ([project-files.md](project-files.md)).
- **Docking windows.** Tab and Shift+Tab move the focus between the zones of the project window, as in the reference
  (#379, [docking.md](docking.md)), and the zone with the focus is framed. The menus take Up, Down and Enter once open,
  Left and Right move between the menus of the menu bar, and Alt on its own opens the File menu on Windows and Linux
  ([main-menu.md](main-menu.md)); the setup panes with the keyboard are #460.
- **Key commands.** Every key command can have keys of its own ([key-commands.md](key-commands.md)), also commands
  without default keys such as `project.addSamplerTrack`, which opens the add track dialog on its Sampler page.

## Visible focus

RmlUi gives a control the pseudo-class `:focus-visible` when the keyboard focused it, not the mouse. Every theme draws
its focus ring (`focus-ring.svg`) over the control's own skin for each of its states, so a checked toggle or check box
still looks checked while it has the focus. Inside the ring runs a line in the theme's background color, so that the
ring also shows on skins filled with the accent, such as the primary button and a checked check box.
`tools/skin/generate.py` makes these rules: each rule that gives a focusable widget a skin, hovered and pressed states
included, gets a `:focus-visible` twin with the ring added, after all other rules so that the ring also shows under the
mouse, and in their order, so that a focused button still looks hovered under the mouse and pressed while the mouse
presses it. Knobs, faders and sliders, whose parts have the skins, get the ring around them; text fields and
drop-down lists show their focus skin; menu items light up as under the mouse.

## Scaling

The user setting `ui.scale` scales the whole UI on top of each monitor's own scale ([settings.md](settings.md),
[themes.md](themes.md)): documents are laid out in `dp` and the skins are SVGs rasterized at each scale, so text and
graphics stay sharp at 200 % and more.

## High contrast

The theme `high-contrast` (`ui.theme`, [themes.md](themes.md)) has white text and borders on black, yellow and cyan
accents, and a focus ring twice as thick as the other themes' (`borderWidths.focusRing` in its `tokens.json`;
`borderWidths.focus` is the width of the frame around the zone with the focus and of curves). It comes from
`tools/skin/generate.py` like the other themes. Its text colors, accents and track colors meet WCAG 2's enhanced
contrast of 7:1 on its backgrounds, and its borders at least 3:1 (WCAG 1.4.6 and 1.4.11). Checked mute, solo, record
and monitor buttons keep their bright colors, and their labels and icons are black on them, as the primary button's
label on the accent and the marks of checked check boxes: 7:1 too.

## Screen readers

GNUbase draws its UI itself with RmlUi, so no OS sees its controls until GNUbase describes them. The spike's findings,
per OS: [Windows](screen-readers-windows.md), [macOS](screen-readers-macos.md), [Linux](screen-readers-linux.md). In
short: one cross-platform library, AccessKit, speaks each OS's accessibility API and fits GNUbase best. GNUbase builds
the tree it needs (below); the adapters that hand the tree to the OSes wait for the decision about the dependency
(#1921).

## The accessibility tree

`ui::Accessibility` (`src/ui/accessibility.h`) reads a window's RmlUi documents on the UI thread and describes what they
show as a tree of nodes: the window, its dialogs, controls and texts. Elements that only lay out others, such as rows,
are left out, and so are hidden elements, closed menus and meters. While a modal dialog shows, the tree has only what
that holds, as nothing else takes input.

- **Roles** come from the elements: `<button>` (a toggle button with `type="toggle"`), check boxes, radio buttons,
  `<select>` (combo box), text fields and `<textdisplay>`, `<knob>`, `<fader>` and `<slider>` (slider), `<valuefield>`,
  `<listview>` (a list, or a table when its rows are `<tr>`) with its rows, tabs, `<menubar>`, open menus with their
  items, `<dialog>`, a shown `<notification>` (status), and text.
- **Names.** A button, an item or a row is called what it shows; a control what its `<label for>`, the `<label>` around
  it, the `.label` beside it in its `.field` or, without a `title`, the text next to it says, and that text is then no
  node of its own. Otherwise the `title` names it, as for buttons with an icon, or the placeholder. A list without a text beside it gets
  its name from a `label` attribute (`data-i18n-label` for the string table, [localization.md](localization.md)), which
  goes before everything else. A `title` that isn't the name is the node's description. A dialog has its title bar's.
- **States and values:** checked, expanded (menu buttons, items with a submenu, drop-down lists and tree rows), selected,
  disabled, focusable, focused and modal; the text of a text field (not a password's), a drop-down list's choice, and a
  slider's and a value field's number with its range.
- **Ids.** A node keeps its id as long as its element lives, and no other node ever gets it, so an adapter can send only
  what changed.
- **Actions.** Press is a click (`Element::Click`), focus the keyboard focus, scrolled into view, and increment and
  decrement are the Up and Down keys on a slider or a value field, so the engine gets the same commands as from the
  mouse and the keyboard. A node that is gone or disabled refuses them.
- **MCP and Lua.** `ui_accessibility` returns a window's tree and `ui_accessibility_action` does an action to a node, as
  `gnubase.ui.accessibility` and `gnubase.ui.accessibility_action` do for Lua ([ui-automation.md](ui-automation.md)).

A new document needs nothing for its tree but controls with a name; `tests/accessibilitytree_ui_tests.cpp` checks that
the core dialogs have no control without one.

### The dependency

AccessKit's C bindings (0.24.0, MIT or Apache-2.0) come as source, which needs Rust 1.87 and fetches the crates it
depends on while it builds, or as one release archive (72 MB) with libraries for every platform. What this means here:

| | Built from source | The release's libraries |
|---|---|---|
| In the repository | a submodule in `ext/`, and the crates vendored for builds without a network | an archive that CMake fetches by its SHA-256, or its libraries in Git LFS |
| CI and developers | Rust on every machine and in every CI job, two targets for macOS's universal binary | nothing to install |
| Linux distribution packages (`packaging/obs`) | Rust 1.87 in each distribution, which the older ones lack | not allowed by most distributions' own rules; packages would be built without it |

Neither is a submodule that builds with the C++ toolchain, as the project's other third-party code is, so it needs a
maintainer's decision. The adapters are the same for both: per window `accesskit_windows_subclassing_adapter` and
`accesskit_macos_subclassing_adapter` on SDL's window, `accesskit_unix_adapter` on Linux, each fed with this tree after
an update that changed it and calling the actions above on the UI thread.

## Not yet

The adapters to the OSes' screen readers (#1921); the event display, whose tracks and events are drawn on a canvas and
have no nodes; the setup panes with the keyboard (#460); keyboard
focus in the zones' own panels beyond the zone, such as moving between the tracks of the track list, which come with
those panels; a focus ring outside a control's box rather than on its edge.

## Checks

- `tests/accessibility_tests.cpp` drives the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md)) with keys only: the
  add track dialog through all its kinds of controls, with Tab around the ends both ways, a drop-down list opened,
  stepped and closed, and Escape closing an open list before the dialog, adding tracks with Enter on the focused
  button; Unsaved Changes cancelled with Enter on the focused Cancel and discarded with Space on Discard; Save as
  Template named in its focused field and saved with Enter; and the start screen creating a project from a template,
  with its Create button and with Enter on the list. The focused controls show their focus.
- `tests/accessibilitytree_ui_tests.cpp`: the tree of a page with every widget (roles, names, values, states, what is
  hidden, menus open and closed), the actions and the ids, the focus as it moves, and the add track dialog, Save as
  Template and the start screen with every control named, a track added with the reader's actions alone.
- `tests/widgets_tests.cpp`: Tab passes a disabled value field and a disabled list view.
- `tests/theme_tests.cpp`: every theme draws the focus ring for each focusable widget in each of its states, hovered
  and pressed too, as wide as its tokens say; the high contrast theme's colors meet the contrast ratios above, also
  the labels, icons and marks on its filled buttons, toggles and check boxes.
- `tests/window_tests.cpp`: the high contrast theme's page of widgets against its golden image, and in every theme the
  focus ring stands out from the skin of each kind of focusable widget (`tests/data/ui/focusable.rml`): buttons, the
  primary and checked ones too, the checked track toggles, a checked check box and radio button, a list view and a
  value field, and around knobs, faders and sliders, which get the ring alone, from the page beside them.
