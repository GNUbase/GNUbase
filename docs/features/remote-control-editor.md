# Remote Control Editor

The Remote Control Editor defines a plug-in's mapping to the controls of hardware controllers (#194, reference manual
pp. 1083-1087): for each plug-in, layouts per hardware type, with pages of cells that assign the plug-in's parameters to
knobs and switches, with labels and control styles. The engine's part is `src/engine/midi/remotecontroleditor.cpp`,
the window `src/ui/remotecontroleditor.cpp`.

- **The window** (pp. 1083-1087, `resources/ui/remote-control-editor.rml`). Remote Control Editor in a loaded slot's
  context menu (the inspector's, a mixer strip's and the channel settings window's inserts) opens the window of
  `ui::RemoteControlEditorWindow` for that plug-in; while it is open, the entry of another slot shows that plug-in in
  it, and a remoteControlEditor.changed of another client that the window itself hasn't edited follows. Its header has
  the plug-in's name, the layout selection `#remote-layouts`, which shows the hardware type of the layout that the
  editor shows and offers the ones that the plug-in has a layout for, Set up Cell Layout (`#remote-cell-layout`, which
  opens the Cell Layout Configuration below), and the toolbar: Get Default Factory Layout (`#remote-factory`), Remove
  All Assignments (`#remote-remove`), Activate/Deactivate Learn Mode (`#remote-learn`) and Activate/Deactivate
  Assignment Inspection View (`#remote-inspect`), both `.checked` while they are on, and Apply Current Layout
  (`#remote-apply`, on only while the editor has changes to save). Below, the layout section shows the cells of one
  page (`#remote-cells`, each `.remote-cell` with its index, its long label and the name of the parameter that its
  knob assigns, the selected one `.selected`), with Previous Page, the page number, Next Page, Add New Page and
  Remove Current Page (`#remote-page-previous`, `#remote-page`, `#remote-page-next`, `#remote-page-add`,
  `#remote-page-remove`) below it.
  The inspector (`#remote-inspector`) edits the selected cell: its long, short and tiny labels (up to 128, 8 and 4
  characters), the parameter of its knob with the knob's control type, Invert Control Value and Hide When Inactive, and
  the same for each of its switches. A click on a cell selects it, a change of a label, a parameter or a control type
  changes the cell, and the status bar (`#remote-status`) tells what the element under the mouse does; it is two lines
  tall and scrolls the help that needs more, so that a help text moves nothing that a drag goes on over. A cell whose
  parameter the plug-in doesn't have at the moment, such as a hidden one or one of a plug-in that isn't loaded, offers
  it as Not Available and keeps it. A double-click on a cell selects it and gives the keys to the list of the plug-in's
  parameters of its knob (p. 1086), which picks the one that they choose. The window of the slot whose plug-in it
  already shows only comes to the front, with the changes in it, and `project.reset` closes it, as its slot may hold
  another plug-in then.
- **Editing the layout** (pp. 1086-1087; the cursor keys on p. 1086, the page buttons and dragging on p. 1087). Add New
  Page appends a page to the layout after the last one, with as many cells as the page that the editor shows has and
  none of them assigning a parameter, and shows it; a layout has at most 32 pages, the schema's limit, and the button
  is off at 32. Remove Current Page removes the page that the editor shows and then shows the page that took its place,
  or the last one while it was the last; it is off while the layout has one page, the fewest it may have. Both are
  changes that Apply Current Layout saves. The cursor keys move the selection between the cells of the page: Left and
  Right by one cell, Up and Down by a row of the cells that the layout section shows, Home and End to the page's first
  and last cell, all of them stopping at the page's ends, and a key that a field of the inspector types belongs to that
  field, while a check box of the inspector takes no arrow key. A press on a cell and a release on another one drags
  it, with `.dragging` on the cell that the mouse holds and `.drop-target` on the cell that it would go to: without a
  modifier the cell moves to a cell that assigns no parameter and the selection follows it, with Alt it is copied to
  the cell it goes to, and with Ctrl the two cells swap their contents. A drag without a modifier that ends on a cell
  that assigns a parameter changes nothing. While a cell is dragged, Previous Page and Next Page turn one page each
  time the mouse enters one of them, so that a drag reaches the cells of the other pages, and letting go on one of them
  turns nothing more. The release ends the drag wherever it happens, also outside the window. A cell that a move leaves
  keeps its switches, without parameters, and so do the cells of a page that the editor adds, which has as many as the
  cells of the page shown: how many switches a cell has belongs to the layout's setup, which the Cell Layout
  Configuration sets.
- **Learn mode** (p. 1085). Activate/Deactivate Learn Mode assigns the parameter that the plug-in panel touches to a
  control of the selected cell: `automation.touched` names it, and the window takes the one whose target is a parameter
  of the plug-in's slot, so a control that another window moves or a parameter that a control of the panel steps to
  goes into the copy. The control is the one that the inspector marks `.selected`, which is the cell's knob until Shift
  and the cursor keys step through the controls of the cell (the knob, then each switch; Left and Up one back, Right
  and Down one on, stopping at the knob and at the last switch). A cell whose long label is empty takes the
  parameter's name, as the factory layouts name their cells. Delete and Backspace clear the assignment of the control
  that the mode marks, a click on another cell selects it with its knob, and Esc ends the mode, also while a list of
  parameters that the user chose from still has the focus. A parameter that the plug-in's list doesn't have, such as a
  hidden one that the plug-in's own window moves, leaves the cell as it is: the engine would refuse an Apply that named
  it. What the mode assigns is a change like any other, which Apply Current Layout saves.
- **The Assignment Inspection View** (p. 1084). Activate/Deactivate Assignment Inspection View replaces the page that
  the editor shows with `#remote-inspection`, which shows the assignment of every cell of the layout: a
  `.remote-inspected-page` per page, with the page's number and a `.remote-inspected-cell` per cell that holds its long
  label and the name of the parameter that each control it assigns changes, the knob's first and then its switches'.
  The page that the layout section shows is `.hidden` meanwhile, Previous Page, Next Page, Add New Page and Remove
  Current Page are off, and the cursor keys leave the selection alone. The two buttons turn each other off: the view
  ends Learn mode, and Learn mode ends the view.
- **The Cell Layout Configuration** (p. 1083, Set up Cell Layout). The button below the layout selection shows and
  hides `#remote-cell-configuration`, the panel between the header and the layout's page; its Close button and Esc close
  it too, the Assignment Inspection View sends it away and disables the button while it shows, and another plug-in in
  the window opens it closed. The panel has a row per cell of the page that the editor shows, `.remote-config-cell` with
  its index and the cell's long label (or its number, `remoteControlEditor.cell`), and below each of them a
  `.remote-config-switch` per switch that a cell of the hardware has (8), turned on with `.checked` while the cell has
  that switch. The drop-down list `#remote-cells-per-page` sets how many cells a page has: a page that has more gives
  its last cells up, with what they assign, and a page that has fewer gets cells that assign no parameter. A number
  that the user chooses sets every page of the layout, as the manual sets it for the layout's pages rather than for one
  of them, while the number that showing the panel puts in the list, of the page that the editor shows, changes
  nothing. A switch that a cell doesn't have adds the switches up to it to the cells that have fewer, which assign no
  parameter and play as Momentary, and one that the cell has takes it and the switches after it away, with what they
  assign. A page whose cell has more switches keeps them, and what they assign, when one turns a switch on elsewhere:
  moving, copying and swapping cells takes their switches along, so the pages of a layout may have their own numbers.
  Both are changes like any other, which Apply Current Layout saves, and the panel shows the cells of the page that the
  editor shows, where another page of the same layout may have other switches for the same cell. Esc closes the panel,
  also while its list of numbers has the focus after a choice.
- **What Apply saves.** The window edits a copy of the plug-in's layouts, which is what the plug-in has saved, or its
  factory layouts while it has saved none: Remove All Assignments clears every parameter of the layout and keeps the
  labels, and Get Default Factory Layout puts the factory layout of the hardware type back in the copy. Apply Current
  Layout sends the copy with `remoteControlEditor.set`, so the window shows what the engine saved, and a change that
  the user makes while that answer is on its way stays. A set that the engine refuses, such as one for a slot that
  went, keeps the copy and the changes in it, and Apply on; its message stays in the status bar until the next action
  on the window, while a read that the engine refuses leaves nothing to show. The entry of another slot drops that
  message, as it was about the plug-in that the window showed. The hardware types' names are the engine's, not the
  string table's.
- **Layouts and cells** (pp. 1083-1086). `remoteControlEditor.get` takes `slot`, an insert slot or a hosted instrument's
  channel, and returns `plugin` and `name`, the plug-in's assignable `parameters` (each with `id` and `name`), the
  `hardware` types the editor offers (`mackieControl`, "Mackie Control"), the `layouts` saved for the plug-in (empty
  when there are none) and the `factory` layouts. A layout has a `hardware` type and `pages`; a page has up to 8
  `cells`; a cell has a `label` (`long` up to 128 characters, `short` up to 8 and `tiny` up to 4, as the hardware
  displays need), a `knob` and up to 8 `switches`. A control is a `parameter` id or null when it assigns none, a `type`,
  `invert` (Invert Control Value) and `hideWhenInactive` (Hide When Inactive). Knob types are `standard`,
  `toggleSwitch`, `ledRing`, `ledRingCounterClockwise`, `centerWidth`, `centerNeutral` and `singleDot`; switch types are
  `momentary`, `increasingStepwise`, `decreasingStepwise`, `increasingStepwiseCycle`, `decreasingStepwiseCycle` and
  `smartSwitch` (pp. 1085-1086). Only one layout per hardware type exists.
- **Factory layouts** (p. 1084, Get Default Factory Layout). The factory layout of a hardware type takes the plug-in's
  remote control pages for the device (its `RemoteControls` pages, without preset pages) as pages, each cell's knob
  assigned to the page's parameter and its long label to the parameter's name cut at 128 characters; an unused control
  is an empty cell. A plug-in without such pages gets pages of 8 of its assignable parameters in order, the last page
  filled with empty cells. Both stop at 32 pages, the layout schema's limit. Empty cells have no parameter and an empty
  label. The shorter labels are empty until set.
- **Saving and resetting** (p. 1084, Apply Current Layout). `remoteControlEditor.set` takes `slot` and `layouts` and
  replaces the layouts saved for the plug-in; an empty list removes them. Every assigned parameter must be one of the
  plug-in's assignable parameters now or one that the plug-in's saved layouts already have, so hidden, dropped or
  unloaded plug-in parameters keep their assignments; the labels, hardware types and structure must fit the schema.
  `remoteControlEditor.reset` takes `slot` and, optionally, `hardware`: it removes the saved layouts of the plug-in, or
  only the one of that hardware type, so that `remoteControlEditor.get` returns the factory layouts again. Both return
  what `remoteControlEditor.get` returns and announce `remoteControlEditor.changed` with `plugin` and the saved
  `layouts`; reset announces it only when they changed.
- **Storage.** The layouts are global, like the other remote controls, saved in the settings folder
  (`remote-control-editor.json`), by the plug-in id that slots store (`<format>:<id>`, e.g. `builtin:gainPan`), not in
  the project: a plug-in has the same layout wherever it is loaded on this computer. They are applied with a loaded
  slot, as the plug-in's parameters tell which parameters exist.
- **Not yet:** the switch layout that the Cell Layout Configuration selects for the pages, which the manual leaves open
  and which turning a cell's switches on and off stands in for; the Add New Hardware Layout button and the Copy Layout
  from Other Tab command, and Tab and Shift-Tab between the layouts, of which one hardware type exists; hardware types
  other than Mackie Control and the hardware controllers reading the layouts (the Mackie Control surface and controller
  surfaces); an entry for the editor in a hosted instrument's panel (the engine reads its layouts by the channel); and a
  plug-in that finishes loading while the window is open, which keeps showing Not Available for the parameters that it
  didn't have yet until the window is opened again.
- **Tests:** `tests/remotecontroleditor_tests.cpp` covers the parameters, hardware types and factory layout that
  `remoteControlEditor.get` returns: a plug-in with more than 8 parameters paged by 8, at most 32 pages, long labels cut
  at 128 characters, and that the factory layout fits `remoteControlEditor.set`; a plug-in's own remote control pages
  as factory pages (without preset pages, an unused control as an empty cell) and a hosted instrument by its channel; a
  refused unknown slot and a channel without a hosted instrument; saving layouts and the event; the refusals (an
  unassignable parameter, labels over 8 and 4 characters, an unknown hardware type and two layouts of one hardware
  type); keeping assignments to parameters that become hidden or go when the saved layout is set again with another
  label; the layouts kept across engine runs with the same settings folder; resetting one hardware type and all
  layouts; and that an empty set removes them. `tests/remotecontroleditor_ui_tests.cpp` drives the window as a user
  does: Remote Control Editor in a slot's context menu opens it with the plug-in's factory layout (its first page of 8
  cells, its pages, the selected cell in the inspector, nothing to apply yet); assigning a parameter, a label and a
  control type to an empty cell and saving them with Apply Current Layout, and Apply on only while there are changes
  to save; Remove All Assignments and Get Default Factory Layout, each saved by Apply; the switches of a saved
  layout's cell; another plug-in of the same channel in the window that is open; a knob and a switch of a parameter
  that the plug-in hides keeping their assignment as Not Available through a label and Apply; an Apply that the engine
  refuses keeping the changes and its message until the next action; the entry of another slot dropping that
  message, so that the help of the element under the mouse shows again; the window of a slot that is chosen again
  keeping them; the window going with `project.new`; the status bar's help for the element under the mouse; and that
  the window has no untranslated text in pseudo mode. Pages: adding one and removing it, each saved by Apply, Remove
  Current Page off while the layout has one page, and Add New Page off at 32 pages, a page that the editor adds with
  as many cells as the layout's pages have. The cursor keys: Left and Right, Home and End, Up and Down a row of the
  cells that the layout section shows, the ends of the page where they stop, and Right with the focus on a check box of
  the inspector. Drag and drop: a cell that a drag moves to a cell without a parameter (with `.dragging` and
  `.drop-target` while the mouse holds it, and the selection on the cell that it moved to), copy with Alt, swap with
  Ctrl, a drag without a modifier onto a cell that assigns a parameter that changes nothing, a drag to another page,
  whose page buttons turn, of which one page turns for each entry of the mouse and none on the release, a release
  outside the window ending the drag, and the switches that a cell keeps when a move leaves it and that a page that the
  editor adds gives its cells.
  Learn mode: the parameter that the plug-in panel touches going into the cell that is selected, which the inspector
  marks, with the parameter's name as the cell's long label and the short one empty, saved by Apply; a parameter that
  the plug-in's list doesn't have, which leaves the cell as it is; Shift and the cursor keys stepping through a cell's
  knob and its switches, which stop at its ends; Delete clearing the assignment of the control that the mode marks, and
  Esc ending the mode, also after a parameter that a list chose. The Cell Layout Configuration: Set up Cell Layout
  opening it with the cells and switches of the page that the editor shows, a saved layout's pages of eight and two
  cells keeping their numbers while it shows and the pages turn, the number of cells taking the last cells of every page
  away with their parameters and giving a page that has fewer cells that assign no parameter, Apply saving the cells of
  every page, the Assignment Inspection View sending the configuration away and disabling its button, and Esc and the
  button closing it, also after the number that its list chose; the switches of a cell turned off and on, which the
  inspector edits, a page whose cell has more keeping them with what they assign, and Apply saving the switches of
  every page's cell; a double-click on a cell giving the keys to its knob's list of parameters, which picks one and
  Apply saves it. The Assignment Inspection View: every page of a five-page factory layout with its cells' labels and
  parameters, the page's own cells hidden and the page buttons off, a saved layout's switches, and Learn mode and the
  view turning each other off.
