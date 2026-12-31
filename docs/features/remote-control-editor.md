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
  editor shows and offers the ones that the plug-in has a layout for, and the toolbar: Get Default Factory Layout
  (`#remote-factory`), Remove All Assignments (`#remote-remove`) and Apply Current Layout (`#remote-apply`, on only
  while the editor has changes to save). Below, the layout section shows the cells of one page (`#remote-cells`, each
  `.remote-cell` with its index, its long label and the name of the parameter that its knob assigns, the selected one
  `.selected`), with Previous Page, the page number, Next Page, Add New Page and Remove Current Page
  (`#remote-page-previous`, `#remote-page`, `#remote-page-next`, `#remote-page-add`, `#remote-page-remove`) below it.
  The inspector (`#remote-inspector`) edits the selected cell: its long, short and tiny labels (up to 128, 8 and 4
  characters), the parameter of its knob with the knob's control type, Invert Control Value and Hide When Inactive, and
  the same for each of its switches. A click on a cell selects it, a change of a label, a parameter or a control type
  changes the cell, and the status bar (`#remote-status`) tells what the element under the mouse does; it is two lines
  tall and scrolls the help that needs more, so that a help text moves nothing that a drag goes on over. A cell whose
  parameter the plug-in doesn't have at the moment, such as a hidden one or one of a plug-in that isn't loaded, offers
  it as Not Available and keeps it. The window of the slot whose plug-in it already shows only comes to the front, with
  the changes in it, and `project.reset` closes it, as its slot may hold another plug-in then.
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
  cells of the page shown: how many switches a cell has belongs to the layout's setup, which the editor can't set.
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
- **Not yet:** the Add New Hardware Layout button and the Copy Layout from Other Tab command (one hardware type
  exists); Learn mode, the Assignment Inspection View and the Cell Layout Configuration; the number of switches of a
  cell, which only a saved layout sets; hardware types other than Mackie Control and the hardware controllers reading
  the layouts (the Mackie Control surface and controller surfaces); an entry for the editor in a hosted instrument's
  panel (the engine reads its layouts by the channel); and a plug-in that finishes loading while the window is open,
  which keeps showing Not Available for the parameters that it didn't have yet until the window is opened again.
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
