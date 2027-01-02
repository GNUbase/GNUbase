# Widgets

GNUbase's widget library (#54): the controls that documents use, with the behaviour users know from the reference
(reference manual pp. 118, 1598 and 1618–1621). The code is in `src/ui/widgets.h`; `app::AppUi` registers the widgets,
so every document in the app and in UI tests has them.

- **Look.** Widgets only change their state: attributes, pseudo-classes such as `:disabled`, and state classes such as
  `.checked`. The shared style sheets in `resources/styles` lay them out and the active theme draws each state from its
  skins ([themes.md](themes.md)), so no widget sets a color, font or skin. Code sets only geometry from data, such as
  where a fader's cap sits, and in the color picker the colors that are its data.
- **Data.** A widget keeps its state in attributes (`value`, `checked`, `disabled`) and reports what the user changed
  with a `change` event whose `value` parameter is the new value. So `data-value` and `data-checked` bind widgets to a
  data model ([architecture.md](../architecture.md#rmlui)), whose handler sends the engine command; the engine's
  events then set the model, and through it the widget (#50, [ui-engine-binding.md](ui-engine-binding.md)). A widget
  that nothing binds keeps the state the user gave it.
- **Automation.** Widgets are plain elements in the DOM, so MCP's UI tools and UI tests read their attributes, classes
  and boxes and drive them with clicks, drags, the wheel and keys ([ui-automation.md](ui-automation.md)).

## Buttons and toggles

- `<button>` is clicked with the mouse, or with Space or Enter while it has the focus. With the `disabled` attribute it
  gets `:disabled`, takes no focus, and clicks pass through it. `button.primary`, `button.icon-only` and the small track
  buttons `button.toggle` (`.mute`, `.solo`, `.record`, `.monitor`) are looks from the theme. Buttons in docking
  windows (`<body class="docking">`) and panel windows, which stay open beside the project such as the markers window
  or the arranger editor (`<body class="panel-window">`), are for the mouse, as in the reference (reference manual pp.
  295-311): a click focuses them, but Tab skips them and Space, Enter and NumEnter go on to the key commands, so Space
  still starts and stops playback after a click on Cycle, a track's Mute or an insert's Bypass (#456, #653, #2016,
  #2961). It is one rule in `resources/styles/base.rcss`, so a new panel's buttons need nothing, and a new window's
  document only its body's class. Dialogs, which are documents of their own without these classes, and setup panes
  (`.setup-pane`) keep Tab, Space and Enter for their buttons.
- `<button type="toggle">` is a toggle button: a click turns it on or off. Its state is the `checked` attribute, as
  for check boxes, shown by the state class `.checked`; it sends `change` with the new state as a bool, so
  `data-checked="muted"` binds it.
- `button.toggle.text` is a toggle labeled with a word: its width is that of the label plus 6 dp of side padding, so
  the label stays inside it, unlike the 20 dp square toggles that hold one letter or an icon (#2492).

## Knobs, faders, sliders and value fields

Widgets with a number share their behaviour (reference manual p. 1598, "Editing - Controls"):

- **Attributes.** `value`, `min` (0), `max` (1), `default` (`min`) and `step` (a hundredth of the range). The value
  stays between `min` and `max`; `change` sends it as a float.
- **Drag** up or to the right for more: a knob or a value field changes over its whole range in 200 dp of mouse
  movement, from wherever it was grabbed (the reference's "Linear" knob mode); a fader's cap and a slider's thumb
  follow the mouse.
- **Fine adjust.** With Shift held, drags, wheel turns and arrow keys change the value ten times more finely. macOS
  turns Shift and the wheel into a wheel across, which counts as the wheel then (`ui/wheel.h`).
- **Wheel and keys.** One wheel line or arrow key (Up and Right for more) changes it by a step. Over a widget the wheel
  turns it rather than scrolling what's around it. The widgets take the focus when clicked, and with Tab.
- **Reset.** Ctrl-click (Cmd-click on macOS) sets the default, which may lie outside `min` and `max`. A value outside
  them shows at the nearer end, and a drag, the wheel or a key changes it from there.
- **Volume scale** (#2916). With `scale="volume"`, for volume faders and send levels in dB with `min="-144"`, the
  travel isn't linear in dB (`widgets::volumePosition`): the bottom is silence, -60 dB is at 3 % of the travel, -24 dB
  at 25 %, -12 dB at 42 %, -6 dB at 55 %, 0 dB at 75 % and the maximum at the top, with straight lines between, so that
  a drag is finest around 0 dB. The wheel and the arrow keys still step in dB, except that one step goes from -60 dB to
  silence and back. The mixers' faders and send knobs, the track list's volume slider and the inspector's volume and
  send level fields have it.
- **Reading and typing values** (#2919, reference manual pp. 465-466). With a `unit` or `decimals` (2) attribute, a
  widget's tooltip shows its value after its title, "Gain: 3.0 dB", while the mouse rests on it and as long as the user
  changes it, by drag, wheel or keyboard ([Tooltips](#tooltips)); a value set by someone else shows there too. The unit
  `pan` reads L50, C and R50, `ratio` 4.0:1, `note` reads a MIDI key as a note name from C-2 to G8 and takes names or
  numbers, any other follows the number; silence on the volume scale reads -inf. A
  double click on a knob types the value into a text field over it, as in a value field: Enter or leaving the field
  takes it, clamped to the range, Escape keeps the old one. A pan takes L50, R50 and C, a volume or send level -inf for
  silence. Code that has text for a widget from elsewhere, as the volume under a mixer's fader does, hands it on with
  `widgets::NumberWidget::enter`.
- **Gestures.** `change` also sends `gesture`, an integer: the changes of one drag, of wheel turns until the mouse
  leaves the widget, of an arrow key until it is released, and a typed value each have one, and the next gesture of any
  widget has a higher one. Documents make a gesture one undo step with it (`EngineBinding::sendStep`,
  [edit-history.md](edit-history.md)). When it ends, also as the widget goes, `EngineBinding::gestureEnded` hears of it
  and lets go of the controls it moved (#2873), and the widget sends the event `gestureend` with the `gesture`, for
  documents in Lua (`ongestureend`). The wheel has no release and the mouse may rest on the widget, so half a second
  after the last turn it lets go in the same way; further turns there still belong to the gesture.
- **Values set during a drag.** While it is dragged, a widget shows the drag's value. A `value` that a document or a
  data binding sets meanwhile, such as the engine's answer to an earlier step of the drag, doesn't move it, and the
  drag goes on from where the mouse put it; when the drag ends, the widget shows the last value set during it, unless
  the drag changed the value after that (#716, [ui-engine-binding.md](ui-engine-binding.md)). A value set while
  `change` is handled, such as the change rounded, is the drag's. The drag goes on from its unrounded value, so a
  document that rounds each change to a step doesn't hold back mouse moves smaller than half a step (#691).
- `disabled` gives `:disabled` and ignores the user.

The widgets:

- `<knob>`: the theme's `.knob` with its `.knob-pointer` turned from -135 to 135 degrees, and between them a
  `<knob-arc>`, which draws the value in its `color` over the skin's ring (#3365): from the default for a pan, from 0 on
  a scale with a middle, such as a gain's, else from the least value.
- `<fader>`: vertical, the `.fader` track with its `.fader-cap`.
- `<slider>`: horizontal, `.slider-track` filled up to the `.slider-thumb` (`.slider-fill`).
- `<valuefield>`: the value as text, with `decimals` (2) and a `unit`, drawn like a display. A double click, or Enter
  while it has the focus, edits it as text (state class `.editing`): Enter, or leaving the field, takes the number
  typed, clamped to the range; Escape, text that isn't a number, or nothing typed keeps the value, so that a value with
  more decimals than the field shows isn't rounded to them. With the unit Hz it takes a note as well, with cents behind a
  space ("A5 -23"). Typing the number shown takes it. With `autofocus`, it is
  edited, all of it selected, whenever it gets a visible focus: when its document shows it focused, or Tab moves to it,
  but not on a click. While it is edited, the wheel and Up and Down still step it, from the number typed if there is
  one, and it stays edited with the new number selected (#548); without `autofocus`, an edited field ignores the wheel
  and the arrows move the caret. When its document shows it, keys typed before the next update go into it too; after
  Tab, a key before the next update starts editing, but only text that comes after that key goes into it. In a dialog it
  is then the main field, which works like a text field: Enter takes the number typed and clicks OK, Escape cancels.
  While the user types, the field's text field sends RmlUi's own `change` events with the text; the field's `change`,
  with the field as its target, has the number.

`<textdisplay>` shows text, its `value` attribute, such as a position in a time format; documents give it the look of
a display with the class `.display`. A double click edits it as text (`.editing`): Enter, or leaving the field, sends
`change` with the text typed as `value`, a string, and the document reads it and sets the value it takes; Escape
keeps the value, and so does a field nothing was typed into. Any typing counts, also typing the text the field
started with: a display may show a rounded value, or one that has moved on since, such as the position during
playback. The transport controls use it for positions ([transport-bar.md](transport-bar.md)).

Code places the parts from the value (the pointer's rotation, the cap's and the thumb's position, the fill's width),
which is geometry from data; the shared style sheet lays out the rest. Value fields parse and print numbers in the C
locale, "-6.5", whatever the system's. Not yet: the reference's other knob and slider modes (circular, jump, ramp),
value fields that step on clicks, and the touch and release events that automation writing will need.

## Meters

`<meter>` shows `value` and `peak` in dB between `min` (-60) and `max` (6). The level shows the lower part of the
theme's `.meter-fill`, which is as tall as the meter, so the gradient keeps its colors at every level; `.meter-peak`'s
top edge marks the peak, and a meter without one hides it. Engine meters reach the UI once a frame (#111) and set the
attributes, through a data model or directly.

## Menus and context menus

- `<menu>` holds `<menuitem>`s and `<menuseparator>`s and stays hidden until it opens, with the state class `.open`:
  under a button whose `menu` attribute names it by id (a second click on the button closes it; a click on another
  button with the same menu, such as another row's cell of the list editor, opens it under that one, and a text field
  being edited, `.editing`, doesn't open it, #1688), or at the mouse on a right click on an element whose `contextmenu`
  attribute names it: the nearest one with the attribute, so an empty `contextmenu` keeps the menu of an element around
  it from opening on a control. With a modifier key held (Ctrl, Alt, Shift or Cmd), the menu that its
  `modifiercontextmenu` attribute names opens instead, if it has the attribute, as the event display's and the key
  editor's toolboxes do ([tools.md](tools.md)); an empty one opens none. It opens inside the window, moved left or up
  where it would stick out. A menu taller than the window gets the state class `.scrolls`: as tall as the window, it
  scrolls its items, until they fit again (#1933). Before it moves inside the window, an opening menu sends
  `menuopen` (`ui::g_menuOpenEvent`) with the parameter `bottom`, the height its window needs to show it whole where
  it opens, so that a floating strip's window can grow for it ([docking.md](docking.md), #2443); when its window's size
  changes while it is open, it goes back to where it opened, inside the window. Code opens one at a point with
  `ui::openMenu` (`src/ui/widgets.h`), as the Alt-click that opens the Choose Track Color pane does
  ([colors.md](colors.md)). Put menus straight into the body, so that no container clips them.
- An open menu whose items come or go moves inside the window again (#1580, #1665). Until the next press, release or
  key, it is placed from where it opened, as if the items had been there then: those that the opening click fills in,
  as the Articulations lane's context menu and the list editor's pop-up menus do, so that a menu that shrinks goes back
  to the mouse. After that it stays where it is while it fits and moves only as far as it must, so that a menu whose
  search field leaves items out doesn't jump. Each move asks for the next update, which shows the menu there; a
  tooltip that moves inside the window once it has its text does the same.
- A click on an item is a click on that item, for the document to handle, and closes the menu. Escape and a click
  outside close it too. A `disabled` item gets `:disabled` and ignores clicks; `type="toggle"` makes an item checkable,
  as for buttons.
- A menu is as wide as its longest label and its widest keys, with a gap between them (#3164).
- A `<menu>` inside an item is its submenu, shown beside the item while the mouse is over it (pure RCSS:
  `menuitem:hover > menu`); a click on that item keeps the menu open. Once laid out, a submenu moves right of its
  item, its first item level with it, or left of the item where only that side has room, and then inside the window
  as far as it must; a menu that scrolls doesn't clip it (#1933). Such an item gets a `.menu-arrow` part when its
  document loads, and again when its menu opens for those that came later, first in the item so that it floats right;
  the themes draw it with their dropdown arrow, turned to point right. Once a key moved the focus in a menu it has
  the state class `.keys` until the mouse moves or goes over another item, and then a submenu that the mouse rests on
  stays hidden unless Right opened it, so that two submenus never show at once.
- Keys: Down and Up move the focus between the items that are shown and not disabled, round the ends, skipping items
  hidden with `display: none` such as those a search leaves out; in a menu without items, such as a setup pane of
  toggle buttons ([docking.md](docking.md)), between its controls as Tab does. Tab and Shift+Tab (with Ctrl, Alt or Cmd
  too) do the same and also reach the menu's other controls, such as a search field, so that the focus doesn't leave an
  open menu for a control outside it while the menu stays open (#524). Enter clicks the focused item. Right opens the
  focused item's submenu (with the state class `.open`) and focuses its first item, unless all its items are disabled;
  Left closes the submenu and goes back to its item. A submenu that keys opened closes when the mouse goes to another
  item of its menu or moves within one, and with its menu. Escape closes the innermost submenu that keys opened and,
  with none open, every open menu. In a menu that scrolls, the keys scroll the item they focus into view (#1933).
- The focus after a menu: a menu that closes with the focus in it gives the focus to its item, if it is a submenu, or
  else back to the element that had it before the menu opened (a text field or list that keeps its keys and its focus
  zone). A press on a title or button with a `menu` attribute takes the focus before the click opens the menu, so the
  menu gives it back to the element that had it before the press (#3048), also when a click on the button closes the
  menu, and when the press or the mouse goes from one menu's title to another's. If that element is gone, hidden or
  disabled, the focus goes to the nearest element around it that is still there and takes it, so that its focus zone
  keeps the keys, and at last to the document; never to a button with a menu, whose Space and Enter would open the menu
  again. What took the focus meanwhile keeps it: the element that a click elsewhere hit, the one that the item's
  command focused, or a dialog that opens during the item's click. When such a dialog closes, the menu gives the focus
  back then, unless something else took it; with another modal dialog still open, that one has the focus, and the menu
  waits until it closes too. A dialog that an item opens later, after a file dialog or an answer from the engine, isn't
  covered. A docking zone that the item's command hid gives the focus to the main zone ([docking.md](docking.md)).
- `<menubar>` holds the titles of menus: elements with a `menu` attribute, usually buttons. While one title's menu is
  open, the mouse over another title opens that one's menu instead; in a title's menu (and its submenus) Right and
  Left open the next and previous title's menu where they don't go into or out of a submenu, with its first item
  focused, skipping hidden and disabled titles and going round. Alt pressed and released on its own opens the menu of
  the first menu bar shown in the window, again with its first item focused, closing other menus, and closes it when
  one of its menus is open. Alt with another key, a modifier, a mouse button or the wheel doesn't, nor in a modal
  document, nor when the window loses or gets the keyboard while Alt is held: SDL then releases the keys held (Alt+Tab)
  or, on Linux, presses them right after the focus event (a window manager's Alt+J), and the window system drops that
  Alt. Nor does AltGr (the right Alt on a Windows layout that has it, as native menu bars have it; on X11 and Wayland
  SDL makes it its own key, the level 3 shift, when the layout has it, which is no Alt) or an Alt that a window
  manager's shortcut used: the window system calls `ui::cancelMenuBarAlt` when the window moves, resizes or changes
  its state while Alt is held, as for Alt and a mouse drag that moves it. A shortcut that leaves the window as it is,
  such as xmonad's Alt+Space (X11 reports its focus grab, which SDL ignores) or any on Wayland (the compositor sends
  no key), still opens the menu (#574). On macOS Alt does nothing, since the menus are in the system menu
  bar there ([main-menu.md](main-menu.md)).

## Tooltips

A text that a style sheet cuts off with an ellipsis (`text-overflow: ellipsis`) where it doesn't fit has a tooltip with
all of it: alone, or after the element's title, "Quick Control 1: Ch 1 Oscillator 1 Cutoff". A drop-down list's selected
text is such a text in the shared style sheet, as are the inspector's labels (#3169, #3170).

An element's `title` attribute is its tooltip: when the mouse has rested 0.6 seconds over the element, or over one
inside it without a title of its own, the document's `<tooltip>` shows the text 20 dp under the mouse, where it rests
then and not where it entered the element, inside the window, with the state class `.shown`. A control that runs a key
command shows the keys bound to it at the end of the tooltip, or the trailing exclamation mark when it has none
([key-commands.md](key-commands.md)). It goes when the mouse moves to an element without a title or leaves the window,
and on a click, a key or the wheel. A widget with a number (`widgets::NumberWidget`) shows its value after the title,
kept up to date: its tooltip stays on a click and the wheel, shows at once when the user changes the value, stays
through a drag wherever the mouse goes, and shows under the widget when the keyboard changes it, until a second after
the key is up, also while the key is held at the end of the range (#2919). The tooltip goes with its
element: no tooltip comes when the element is removed while the mouse rests on it, and a shown one goes when its
element is removed, as when a list under the mouse is rendered anew, or kept elsewhere instead of destroyed. A new
element with a title in the removed one's place, under the resting mouse, gets its tooltip after the usual rest, without
another mouse move; if it has the same title as a shown
tooltip, the tooltip stays as it is, without hiding and showing again (#1121). When the mouse moves from the element
onto a part of an ancestor that no other element covers (the gap between a toolbar's buttons), the tooltip goes and, if
that ancestor has a title, its tooltip comes after the rest, though RmlUi sends no Mouseover there; the same happens
when the element under the resting mouse is removed or kept elsewhere. The tooltip looks at the element under the mouse
itself, and treats an element that has lost its `:hover` like one that is gone. An element whose Mouseover a listener
stops gets no `:hover` from RmlUi, so no tooltip either, and costs no updates while the mouse rests on it; nothing in
the app stops it. Every document gets its tooltip element when it loads, and the plugin keeps it for the mouse moves,
which don't search the document; it lets the mouse through.

## Notifications

`<notification>` shows a message for a moment, such as the tool that a key command chose ([tools.md](tools.md)):
setting its attribute `text`, also to the text it has, shows the text with the state class `.shown` for `duration`
seconds (its attribute, 1.5 by default), then hides it. It lets the mouse through; the document places it, and a
class such as `.tooltip` gives it the theme's look.

## Dialogs

`<dialog>` is a dialog in a document of its own, which the app loads and shows, usually modal
(`ElementDocument::Show(Rml::ModalFlag::Modal)`). It opens in the middle of the window, and dragging its
`.dialog-titlebar` moves it. A dialog that grows later (rows that show, a longer message) and would pass the window's
edge moves back inside it. A dialog taller than the window, also once the window gets shorter under it, gets `.scrolls`,
as menus do: as tall as the window, it scrolls what it holds (#1933). Escape closes it with the result `cancel`, or
first an open drop-down list; Enter clicks its `button.primary`, also from a text field and a value field with
`autofocus`, but not from a multi-line text field or another value field being edited, and not when the focused control
takes Enter itself: a button clicks itself, a drop-down list opens and closes, another value field starts editing. A
click on an element with a `result` attribute closes it with that result. Tab and Shift+Tab move the focus between its
controls, around the ends ([accessibility.md](accessibility.md)). Closing sends the event `close`
(`ui::g_dialogCloseEvent`) with the parameter `result`, then closes the document, once: a dialog that is closing doesn't
close again. The app closes a dialog the same way with `ui::closeDialog`, e.g. to cancel the open project dialog when
the user quits.

How it works: an RmlUi plugin (`RmlUi::registerPlugin`) gives every document a tooltip and listens to it in the capture
phase, before its elements: for `contextmenu` and `menu` attributes, titles, clicks outside open menus, Escape, the
mouse over menu bar titles, Alt, and its dialog's keys, which text fields would otherwise keep to themselves.

## Tabs

RmlUi's `<tabset>` with its `<tab>`s and `<panel>`s: a click on a tab shows its panel and gives the tab `:selected`.
The theme draws them; the widget library adds nothing.

## List, tree and table views

`<listview>` is a list, tree or table of rows that the user selects: its `<listitem>`s, or the rows (`<tr>`) of the
`<table>`s in it, except those of their `<thead>`s. A list view can hold several tables, also at different depths, such
as the edit history's done and undone steps with a separator between them ([edit-history.md](edit-history.md)): its
rows are in the document's order. Each row has a `value` attribute (without commas).

- **Selection.** A click selects a row. With the `multiple` attribute, Ctrl-click (Cmd-click on macOS) adds or removes a
  row and Shift-click selects the rows from the last one clicked; with `shiftdeselects` too, Shift-click on a selected
  row deselects it, as in the track list ([track-list.md](track-list.md)). Up and Down move the selection, Shift extends
  it, Page Up and Page Down move it by one row less than the view shows (a table's header rows don't count), Home
  and End go to the first and last row.
  Selected rows have the state class `.selected`. The view's `value` attribute is the selected rows' values separated by
  commas, and `change` sends it, so `data-value` binds the selection both ways, also when `data-for` makes the rows.
  Rows that code adds, removes or replaces with new elements, all of them or only some, keep the selection that the
  view's `value` gives, also with as many rows and the same value, and so do rows that keep their elements but get
  other values, as when `data-for` reorders its items. When only some rows changed and the `value` didn't, the keys'
  row and the Shift-click anchor stay where they were if their rows kept their elements and values; otherwise the keys
  and Shift-click go from the first selected row. A keys' row or an anchor that a collapsed parent hides counts as the
  nearest shown row above it, and a Shift range deselects the hidden rows. A click or a key before the next update
  finds the view caught up as well: with the new rows selected and shaped as a tree, and with a `value` that code set.
  Clicks and keys in a form control in a row, such as a text field, are the
  control's and don't change the selection, and neither does a click on a control that opens a menu (a `menu`
  attribute), such as the track list's track versions arrow ([track-versions.md](track-versions.md)), so that its menu
  works on the rows that are selected, nor one with a `keepselection` attribute, such as the track list's Mute, which
  works on its own row.
- **Scrolling while dragging.** With the `dragscroll` attribute, a drag of an element in the view (`drag: drag`)
  scrolls the view while the mouse is above or below it, by ten times as far as the mouse is past the edge each second,
  also while the mouse is held still. The drag's end, the button going up over the view, the view losing the focus, and
  the dragged element being removed from the view or no longer held (`:active`) stop it: RmlUi drops a drag without a
  dragend when its element is removed, and a focusable element passes the focus to its parent in the view then, so
  the view doesn't blur. The edit history's separator uses it.
- **Trees.** Rows with a `level` attribute (0 at the top) make a tree: the rows that follow a row with a higher level
  are its children, shown while it has the `expanded` attribute. The view gives tree rows a `.tree-indent`, sized from
  the level (16 dp a level), and a `.tree-toggle`, which the theme draws as an arrow; parents get the state classes
  `.parent` and, when expanded, `.expanded`, and rows inside a collapsed parent `.hidden`. A click on the toggle, or
  Right and Left on the selected row, expand and collapse it and send `toggle` (`ui::g_treeToggleEvent`) with the row's
  `value` and `expanded`. The rows are flat, so data models describe trees as lists with levels.
- **Tables.** `table`, `thead`, `tbody`, `tr` and `td` are laid out as tables; selected body rows look like selected
  list items. Not yet: sorting by a column and resizing columns.

## Splitters

`<splitter>` between two elements of a flex row or column moves the boundary between them when dragged: it sets the
width or height of the element before it, or with `resize="next"` of the element after it (without its padding and
borders), between its `min-width` or `min-height` and taking all of the row's or column's flexible elements down to
their minimums, or the element next to the splitter on the other side when none of them is flexible. It sends `change`
with that size in dp, e.g. for a workspace to keep. In a column it has the state class `.column`; the theme's grip
shows which way it moves. The docking system's zones are sized with splitters ([docking.md](docking.md)).

## Color picker

`<colorpicker>` picks a color, its `value` attribute `#rrggbb` (reference manual pp. 118-119): a field picks the
saturation (left to right) and the value (bottom to top) for the hue that the hue strip beside it picks, both from a
click and through a drag; value fields edit hue (0-360), saturation and value (0-100), and red, green and blue
(0-255). Two swatches show the color the picker started with and the new one. Each change sets `value` and sends
`change` with it, so `data-value` binds the picker; the value fields inside send their own `change` events with
numbers. A grey keeps the hue it had, so turning the saturation up again doesn't jump to red. The field's gradients
and the hue strip are in the themes; code gives the field its hue and the swatches their colors, the one place where
code sets a color, since there the color is the user's data: `background-color` only, as CLAUDE.md's UI conventions
allow (`tests/stylerules_tests.cpp` lists the files that may). Dialogs put the
picker next to their OK and Cancel buttons. Not yet: the reference's context menu to copy, paste and reset colors.

## Equalizer display

`<eqdisplay>` (`src/ui/eqdisplay.h`, #2922) shows what a channel's equalizer does to the sound (reference manual
p. 480): the frequency from 20 Hz to 20 kHz on a logarithmic axis, the gain from -30 to 30 dB, and over a grid at 0 dB,
100 Hz, 1 kHz and 10 kHz the summed response of the equalizer's bands and the pre section's low and high cut that are
on. Code gives it the settings with `setSections`; the response is `engine::eqResponse`, from the coefficients the
engine filters with at the project's sample rate. A bypassed equalizer doesn't count in that curve (`<curve
class="line">`): what it would do is a second one, `line bypassed`, and its points are `.bypassed`. Each band that is on
has a point, `.eq-point` with its `band` number; a cut's stays at 0 dB. The cuts of the pre section have none.

- A click where no point is turns on the band nearest in frequency that is off, there; with all four on it does
  nothing.
- A drag moves a point's frequency and gain, with Ctrl (Cmd on macOS) only the gain, with Alt only the frequency, and
  with Shift up and down the Q-factor.
- A double click on a point turns its band off.

Each change shows at once and sends `change` with `band` (1 to 4), those of `on`, `frequency`, `gain` and `q` that
changed, and `gesture`, the same for a press and its drag, which is so one undo step. As a dragged knob, the dragged
band shows the mouse's settings until the mouse lets go. With the attribute `labels` the axes have labels. While the mouse
is over it, `.eq-readout` says at the top which frequency, note (with cents) and gain are there (#3370).

## Fade display

`<fadedisplay>` shows a fade's curve (reference manual pp. 386, 390), from its attributes as `audioEvent.setFades` takes
a fade: `shape`, `interpolation`, and `points` as `position:gain` pairs separated by spaces, a fade out's (`fade="out"`)
backwards. A press on a point grabs it, elsewhere it adds a point there; a drag moves it between its neighbours, and a
release outside the display removes it. Each change sets `points` and sends `change` with them as `value`; the release
sends `gestureend` as well when the points differ from those at the press, so a click on a point without a movement
sends nothing. A `disabled` attribute makes it take no edits, as the crossfade editor's Equal Power mode has it. With
`splice` (a fraction between 0 and 1), the crossfade's splice point, the curve and the faded waveform stretch around it
as the engine plays them, and a dashed `<curve class="splice">` marks it (pp. 390-392). The curve and the points'
handles are `<curve>` elements over it (classes `line` and `handles`), which the themes style as they style the
automation curves, so the widget needs no colors of its own. Behind them, `peaks` (`low:high` pairs of the fade's
stretch, as `media.peaks` gives columns) is drawn by two `<waveform>` elements: `unfaded`, as it is, which the shared
style sheet makes lighter, and `faded`, as the fade plays it (p. 386). The fade dialog and the crossfade editor use it
([fades.md](fades.md)), and the offline processing window's Fade In and Fade Out panels.

`<envelopedisplay>` shows the Envelope process's curve (reference manual p. 589): `points` as `position:volume:curve`
triples separated by spaces, a position from 0 to 1 across the display, the volume in dB from -144 to 20 on the event
volume line's scale (silence at the bottom, 0 dB in the middle, +6 dB at the top), and the curve bend, with
`interpolation` (`spline`, `dampedSpline` or `linear`, the default) as the engine plays them. A press grabs a point or
adds one, a drag moves it within its neighbours and the volume range, and a release outside removes it, unless it is the
only point. Each change sets `points` and sends `change` with them as `value`; the release sends `gestureend` as well
when the points differ from those at the press, so a click on a point without a movement sends nothing. The curve and
the points' handles are `<curve>` elements over it (classes `line` and `handles`). The Envelope panel of the offline
processing window uses it ([offline-processing.md](offline-processing.md)).

`<crossfadedisplay>` shows both events of a crossfade in one display (reference manual pp. 389-393): behind everything
a `<div class="area">` shades the crossfade area, then for each event (`out` and `in`) a `unfaded` and a `faded`
`<waveform>` as in the fade display (classes `unfaded out`, `faded in` and so on, so that a theme can draw the fade in
event in a color of its own), and over them for each fade a `<curve class="line out">` or `line in`, its dashed
`<curve class="splice out">` with a `<curve class="handles out">` at its top. Everything is a fraction across the
display, left to right, so that the document zooms it by choosing what the display covers: `area`, `out-span` and
`in-span` (the parts of the events shown) and `out-fade` and `in-fade` (the stretches the fades play over), each
`from:to`, which may reach beyond 0 and 1; `out-splice` and `in-splice`, the splice points through their stretches;
`out-peaks` and `in-peaks`, the waveforms of the spans; and `out-shape`, `out-interpolation`, `out-points` and the
same for `in-` as a fade display has them. Each fade has four handles, the points of its `<curve class="handles">`
in this order: `splice` (the top of its dashed line), `length` (at the top, the fade out's start or the fade in's
end), `resize` (at the bottom, the area's edge: the fade out's end, the fade in's start) and `middle` (on the curve at
the splice point). A press within 6 dp of a handle grabs the nearest; a drag of a splice point moves it within its
stretch and sets its attribute, and all four send `change` with the `side` (`in` or `out`), the `kind`, `start` (where
the handle was grabbed across the display), `final` (true on release) and `value`: the new splice point for `splice`,
else where the handle is across the display. `splice` and `length` send each move, `resize` and `middle` only the
release, and are drawn where the mouse holds them until then. The document makes of `length` what it likes by setting
the fade attributes.

## Checks

`tests/widgets_tests.cpp` drives each widget in the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md)) through
`ui::Automation`: buttons clicked with the mouse and the keyboard, disabled buttons that ignore clicks, and toggle
buttons that turn on and off, look different when on, and follow a data model. Knobs, faders, sliders and value fields
are dragged (also with Shift), turned with the wheel, stepped with the arrow keys and reset with Ctrl-click, their parts
placed where the value says; data-value binds them both ways; the wheel turns them instead of scrolling the page; value
fields take typed numbers, also the number they show, and leave bad ones and values with more decimals than they show
when nothing was typed. Text displays send the text typed with Enter, also the text they started with, and nothing with
Escape or when nothing was typed. Meters show their level and peak at the right heights. Menus open under their button
and at the mouse, inside the window, show submenus on hover, close on an item, a click elsewhere and Escape, skip
disabled items, and work with the keys; items with a submenu show an arrow, and Right and Left go into and out of the
submenu, but not into one with nothing to focus; Tab and Shift+Tab, also with Ctrl or Alt, step through a menu's and a
submenu's items and round their ends without leaving the open menu, also in the project window's menu bar
(`tests/docking_tests.cpp`), and with Down and Up skip a hidden item, also those that the parameter selector's search
hides, where Tab reaches its search field too (`tests/automationtracks_tests.cpp`). In a menu bar the mouse and Right
and Left move between the open menus, also from a submenu, skipping a disabled title, and Alt alone opens the first
menu, closing a context menu, and closes it, leaving the focus out of the closed menu (not on macOS, nor with another
key, a click, a mouse button going up or the wheel, nor when SDL releases Alt as the window loses the keyboard or
presses it as the window gets it, nor when the window moves or resizes meanwhile, nor for AltGr, nor behind a
modal dialog; `tests/menubaralt_tests.cpp`). A closed menu gives the focus back to the text field that had it before
the press on its button, closed by an item, Escape, the button or a press on another menu's button, along the menu bar,
from a submenu and after a press let go elsewhere; to what is around the field when that is gone or disabled; not when
a click elsewhere or an item's listener moved the focus; and after the dialog that an item opened closed, by a button,
Enter or Escape, modal or not, with another dialog over it or not (#3048). A
right click with each modifier key opens the
`modifiercontextmenu`, and the `contextmenu` where an element has no other. Tooltips show after a rest, a shown one
stays when its element is rendered anew with the same title, and they go with the mouse. Notifications show for their
duration, again when set again. Dialogs open in the middle, move by their title bar, and close with Enter, Escape and
their buttons, with the result, and with `ui::closeDialog`, once, also when closed again from its own close event; a
value field with autofocus is edited as its dialog opens, even by keys typed before the next update, and Enter there
clicks OK, while another value field keeps Enter. Tabs show their panels. List views select with clicks, Ctrl, Shift and
the keys, and follow their data; trees expand and collapse by click and keys, with indents by level; tables select body
rows only, and the keys go through several tables in the document's order. Rows rebuilt by code keep the selection given
by the view's `value`: all rows rebuilt twice between two updates, a single row replaced, and rows rebuilt or a `value`
set just before a key or a click, after which Down skips a collapsed parent's children, Right and Left expand and
collapse, and Shift+Down, Shift-click and Ctrl-click extend the rebuilt selection; Shift-click with `shiftdeselects`
deselects a selected row. When code replaces a row that isn't selected, Shift+Up goes on from the keys' row and the
anchor; rows that keep their elements but get other values are selected by value; and in a collapsed parent, Down and
Shift+Down go from the nearest shown row above a selected row, also one that was clicked before the collapse, and the
range deselects the hidden row. A drag held past a view's edge scrolls it with `dragscroll` only, and it stops when the
view loses the focus, when the dragged element is removed (also a focusable one, which passes the focus to the view) and
when that element is no longer `:active` without a dragend; splitters move the boundary in a row and in a column, never
below nothing. The color picker picks from its field, its hue strip and its numbers, draws the old and the new color,
and follows its data. `widgets::fill` drops a fill of a drop-down list from the change that its own fill sends, also
with a fill of another list in between, so the list keeps the options of the fill that sent it (#1719), and also from
the change of another list that its change fills, at any depth (#1748). The splitters test also checks room taken from
a flexible element that isn't next to the splitter, and the fallback to the element beside the splitter when no element
of the row is flexible.
