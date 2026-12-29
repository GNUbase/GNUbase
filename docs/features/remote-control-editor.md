# Remote Control Editor

The Remote Control Editor defines a plug-in's mapping to the controls of hardware controllers (#194, reference manual
pp. 1083-1087): for each plug-in, layouts per hardware type, with pages of cells that assign the plug-in's parameters to
knobs and switches, with labels and control styles. The engine's part is `src/engine/midi/remotecontroleditor.cpp`; the
editor window comes later.

- **Layouts and cells** (pp. 1083-1086). `remoteControlEditor.get` takes `slot`, an insert slot or a hosted instrument's
  channel, and returns `plugin` and `name`, the plug-in's assignable `parameters` (each with `id` and `name`), the
  `hardware` types the editor offers (`mackieControl`, "Mackie Control"), the `layouts` saved for the plug-in (empty when
  there are none) and the `factory` layouts. A layout has a `hardware` type and `pages`; a page has up to 8 `cells`; a
  cell has a `label` (`long` up to 128 characters, `short` up to 8 and `tiny` up to 4, as the hardware displays need), a
  `knob` and up to 8 `switches`. A control is a `parameter` id or null when it assigns none, a `type`, `invert` (Invert
  Control Value) and `hideWhenInactive` (Hide When Inactive). Knob types are `standard`, `toggleSwitch`, `ledRing`,
  `ledRingCounterClockwise`, `centerWidth`, `centerNeutral` and `singleDot`; switch types are `momentary`,
  `increasingStepwise`, `decreasingStepwise`, `increasingStepwiseCycle`, `decreasingStepwiseCycle` and `smartSwitch`
  (pp. 1085-1086). Only one layout per hardware type exists.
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
- **Not yet:** the Remote Control Editor window and its menu entry in a plug-in panel; Learn mode and the Assignment
  Inspection View; the Cell Layout Configuration and the editing of pages and cells (moving, copying and swapping cells,
  Add New Page and Remove Current Page, cursor keys and drag and drop); the Copy Layout from Other Tab command; hardware
  types other than Mackie Control and the hardware controllers reading the layouts (the Mackie Control surface and
  controller surfaces).
- **Tests:** `tests/remotecontroleditor_tests.cpp` covers the parameters, hardware types and factory layout that
  `remoteControlEditor.get` returns: a plug-in with more than 8 parameters paged by 8, at most 32 pages, long labels cut
  at 128 characters, and that the factory layout fits `remoteControlEditor.set`; a plug-in's own remote control pages
  as factory pages (without preset pages, an unused control as an empty cell) and a hosted instrument by its channel; a
  refused unknown slot and a channel without a hosted instrument; saving layouts and the event; the refusals (an
  unassignable parameter, labels over 8 and 4 characters, an unknown hardware type and two layouts of one hardware
  type); keeping assignments to parameters that become hidden or go when the saved layout is set again with another
  label; the layouts kept across engine runs with the same settings folder; resetting one hardware type and all
  layouts; and that an empty set removes them.
