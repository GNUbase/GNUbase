# MIDI devices and patch banks

MIDI devices stand for external instruments with their patches by name, and a MIDI track chooses its patch, the
program and bank it sends to its instrument (#136, reference manual pp. 1108–1114).

- **A MIDI track's patch** (p. 1108). `channel.set` `program` (0 to 127) and `bank` (0 to 16383), `null` for none, the
  default, are a MIDI channel's patch. The channel sends it to its instrument as a program change on its MIDI channel
  (`midiChannel`, channel 1 for Any, [mixer.md](mixer.md)), after bank select MSB (CC 0) and LSB (CC 32) when it has a
  bank: whenever they change, also while the transport stands, and again where playback starts, locates or jumps, so the
  instrument has the patch wherever playback begins. Rerouting sends the patch, MIDI volume and pan to the new
  instrument at once. Stopping at the playback cursor sends none of them again; returning to the start or locating while
  stopped does. A silent MIDI track (muted, soloed out or disabled) sends neither, and once it is heard again only a
  patch that changed meanwhile ([track-list.md](track-list.md)). Without a program nothing is sent, also with a bank. It
  is a static lane of the channel's automation, before the MIDI volume and pan (`PlayedLane::Kind::Program` in
  `src/engine/audio/automation.h`), so the audio thread only emits an event it was given; a program change of a part
  plays over it where it is. `project.get` shows them with the channel, the project file keeps them in GNUbase's entry,
  and undo takes them back. The channel of an external instrument has a patch too, for the instrument's MIDI device
  ([external-hardware.md](external-hardware.md)).
- **MIDI devices** (pp. 1109–1114) are the user setting `midi.devices`, so they belong to the user, not to a project, as
  in the reference: devices by name, each with banks, each bank a name, patches and optional folders, each patch a name,
  a program, an optional bank and an optional folder it is listed in, a path with `/` between nested folders
  (`Keys/Pianos`). A bank's `folders` are folders it keeps while no patch is in them. `midiDevice.install` installs one:
  with `template` `gm` General MIDI's 128 programs in the bank GM, in folders by family (the reference's GM Device), or
  with `empty`, the default, no banks (Define New). `midiDevice.remove` removes one. Banks and patches are edited with
  `midiDevice.set` (one installed device's `name` and `banks`, returning the device) or `settings.set`; both check the
  same schema. A MIDI track names a device with `channel.set` `device` (empty for none); a device that is removed keeps
  the tracks' program and bank. A device's `output` (`midiDevice.set`) is the MIDI output port it is connected to, where
  its tracks play unless they play to an instrument or a port of their own ([midi-output.md](midi-output.md)); Export
  Setup leaves it out, as it belongs to the machine. A device's `controllerNames` are the names it gives MIDI
  controllers ([controller-names.md](controller-names.md)); `midiDevice.set` replaces them, and Export Setup and Import
  Setup carry them.
- **The inspector** (p. 1113, [inspector.md](inspector.md)). Its Routing section has three more rows on MIDI tracks:
  Device (`select[control=device]`: No Device, the installed devices, and a device the track names that isn't
  installed, "(not installed)"), Bank (`textdisplay[control=bank]`, "Off" or 1 to 16384: a double click types it,
  anything else is Off) and Program (`select[control=program]`). Without a device the program selector offers Off and
  1 to 128 and keeps the bank; with one, the Bank row goes (`.unavailable`) and the program selector offers Off and
  the device's patches by name ("Folder / Name", with the bank's name first when the device has several banks), each
  with its program and bank, and lists the track's own patch as "Program N" if no patch has it. Programs and banks
  show from 1, as in the reference; the engine counts from 0, as MIDI does. The inspector follows `settings.changed`.
- **The track list's Programs** (p. 195, [track-list.md](track-list.md)): the track control `program`
  (`select[control=program]`) on MIDI tracks, which the track controls settings dialog adds. It offers what the
  inspector's program selector offers, from the same code (`src/ui/midipatches.h`), and follows `settings.changed`. On a
  track that plays an external instrument, both offer the patches of the instrument's MIDI device, and so does the
  instrument rack.
- **The MIDI device manager** (pp. 1109–1113): `resources/ui/midi-devices.rml`, a modal dialog that the UI command
  `window.midiDeviceManager` opens, as Studio > More Options > MIDI Device Manager does ([main-menu.md](main-menu.md));
  running it again brings the open one to the front. It lists the installed devices and shows the selected one's patch
  banks as a tree of banks, folders and patches with their programs and banks. Install Device installs a GM Device or a
  new one (Define New) with the name typed and selects it; Remove Device removes the selected one. Changes go to the
  engine at once (its Lua runs `midiDevice.install` and `midiDevice.remove`), and failures show at the bottom. The open
  dialog follows `settings.changed`, keeping the selected device while it is installed, and groups patches by folder
  even when they are interleaved in the setting. Enable Edit unlocks Create Bank, New Folder, New Preset and Add
  Multiple Presets, renaming a bank, folder or preset, editing a preset's program (1 to 128), optional bank (blank or 1
  to 16384) and folder, removing a bank, folder or preset, and moving presets by drag and drop (p. 1111). Apply writes
  these edits with `midiDevice.set`; invalid numbers leave the setting unchanged. A preset's folder field groups it with
  other presets of that folder; a blank field puts it directly in its bank. Add Multiple Presets takes a count and uses
  the selected preset's name (with numbered suffixes), starting program, bank and folder, or starts at program 1 without
  a template. The range must fit programs 1 to 128. Backspace in the patch tree removes its selected bank, folder or
  preset when Enable Edit is on.
- **Folders** (p. 1111). New Folder makes a folder ("New Folder", numbered when the name is taken) in the selected bank
  or folder, or in the selected preset's folder, and keeps it while it is empty; New Preset and Add Multiple Presets add
  theirs in the selected folder too. Folders nest: the tree shows a folder's subfolders and presets in the order they
  first appear in the bank's patches, then its folders without presets. Renaming a folder (a name without `/`) takes the
  folders and presets inside it along, and removing it removes them. A preset dragged onto a bank or a folder goes to
  its end, one dragged onto a preset goes before it, into that preset's bank and folder. The folder it leaves stays,
  also once it has no preset left.
- **Bank Assignment** (pp. 1109, 1111). A device with several banks can give a MIDI channel one of them:
  `bankAssignment`, the bank's index in `banks` by the channel's number from `"1"` to `"16"`, which `midiDevice.set`
  replaces (a channel it leaves out uses all banks) and keeps by index when it is left out, dropping indices past the
  last bank, so a caller that removes a bank passes the shifted assignment, as the manager does. The inspector's program
  selector on a track whose MIDI channel has a bank (Any counts as 1, GNUbase's choice) offers only that bank's patches,
  without the bank's name. The manager shows it for a device with several banks (`#bank-assignment`): a MIDI channel and
  its bank, All Banks for none; a bank that the manager removes takes its channels' assignment with it, and the channels
  of the banks after it keep theirs (`tests/mididevices_ui_tests.cpp`, `tests/midipatches_tests.cpp`).
- **Export Setup and Import Setup** (pp. 1110, 1115). `midiDevice.export` writes every installed device, with its banks,
  patches and Bank Assignment, into a MIDI device setup file: XML of GNUbase's own, `<MidiDevices>` with a `<Device
  name>` each, its `<Bank name>`s with their `<Patch name program bank folder>`s and `<Folder name>`s, and its
  `<BankAssignment channel bank>`s, programs and banks from 0 as in `midi.devices`. The reference's setup files have a
  format of their own, which GNUbase doesn't read. `midiDevice.readSetup` lists a file's devices without installing
  them, and `midiDevice.import` installs the ones it names, or all: a name that is installed already or that the file
  doesn't have installs none, and the file's devices are checked against the schema of `midi.devices`. The manager's
  Export Setup asks for the file (`MIDI Devices.xml` at first, `.xml` added when the name has no extension) and shows
  why the export failed; Import Setup asks for a file and opens Import MIDI Devices
  (`resources/ui/import-midi-devices.rml`), which lists its devices with a check box each, checked unless a device of
  that name is installed, and installs the checked ones with OK, or shows why it couldn't. They are the UI commands
  `midiDevice.exportSetup` and `midiDevice.importSetup`.
- **Device panels** (pp. 1115–1117, and the separate document MIDI Devices it cites, pp. 10–17). A device's `panels`
  (`midiDevice.set`, kept when left out, an empty list removes them) are panels of control objects assigned to MIDI
  controllers: each panel a name, the node it belongs to (`node`, the path of a node of the device, empty or left out
  for the device itself; `midiDevice.set` and Import Setup refuse a node the device doesn't have), the MIDI channel it
  sends on (`channel`, 1 to 16, 1 if left out), its size in dp (`width` and `height`, the general size 352 by 352 when
  left out) and its controls in their z-order, the first at the back; each control a name, a `kind` (`knob`, the
  default, `fader`, `dataEntry`, a value field, `switch`, `label`, or `background`), where it is on the panel (`x`, `y`,
  `width` and `height` in dp from the panel's top left corner, at the kind's own size when the size is left out; a
  control without a place is laid out in the panel's flow of controls), the `controller` it sends (0 to 127), a range
  from `min` (0) to `max` (127) and the `default` it starts at (`min`). A control of the kind `label` is only its name
  and has no controller; a `background` is its name and its `color` (`#rrggbb`, the theme's when left out) and has no
  controller either; a `subpanel` is the `panel` it embeds, the name of a panel of a node below its own panel's, at its
  place and at that panel's size, and has nothing of its own but that (MIDI Devices pp. 18-20). Panels of a device and
  the controls of a panel have names of their own, a default lies within its range, and a switch's default is its `min`
  or its `max`; `midiDevice.set` and Import Setup refuse other panels, a subpanel that names a panel the device doesn't
  have, one of the panel's own node or of a node above it, which also keeps a panel from embedding itself, and a
  subpanel with a controller, a range, a parameter or a size of its own.
  `midiDevice.sendControl` sends a control's value, within its range (a switch only its `min` or `max`), as a controller
  message on the panel's channel to the device's `output`, now, from the command thread, as `midi.reset` does
  ([midi-output.md](midi-output.md)); without an output it sends nothing and says so (`sent`). The panel keeps the value
  either way until GNUbase quits: `midiDevice.panelValues` returns the values of a device's controls, their defaults
  before the first move, and the event `midiDevice.controlChanged` announces each move, so every view of a panel shows
  the same. Export Setup and Import Setup take the panels, structure, SysEx messages and snapshots along, panels as
  `<Panel name node channel width height>`s with their `<Control name kind panel controller min max default parameter
  node x y width height color>`s. The manager's Open Device (p. 1115) opens the selected device's panels
  (`resources/ui/midi-device-panel.rml`, the Lua function `gnubase.ui.openDevicePanel`) in a window of their own beside
  the project, which shows another device when that one is opened: the device's nodes beside the list of the chosen
  node's panels, one panel at a time, chosen by name, at its size when it has one, each control at its place when the
  panel places it, as a knob, a fader, a value field or a check box for a switch, at the value it has, which shows below
  it, and each background as a rectangle of its color; a subpanel's own objects show in the panel that embeds them, at
  the subpanel's place plus their own, and send on the panel that they belong to, on its channel. A panel without a
  width and height, which the general size stands for, shows its placed objects as they are: the area they are placed
  on has a size of its own only when the panel has one, and only then clips them at it. Every change of a
  control sends it; the panel says so when the device has no output, and follows `settings.changed`. GNUbase's panels
  are a format of its own, as the reference's panel files have no published schema.
- **A panel of identical nodes** (MIDI Devices pp. 19–20). A node whose `sameAs` names another one shares its parameters,
  and with them its panels: a panel made for channel 1 exists for channels 2 to 16 as well, one panel and not sixteen,
  and each of those views has its own MIDI channel and its own values of the parameters and of the controls. The panel
  window lists such a panel for every node that shares its node's, and a subpanel's `node` names the node whose view of
  the panel it embeds — the panel's own node or one that shares it, below the panel's own node too, and refused
  otherwise — so that a panel of the device embeds one channel's panel once per channel. `midiDevice.sendControl` takes
  `node`, the node whose view of the panel it moves: a controller goes on that node's MIDI channel, which leaves the
  panel's own `channel` to the panel's own view, and a parameter is that node's. A control's own `node`, which the Edit
  Panel window writes for the parameter that it is assigned to, is the node it acts on — a panel's own node means the
  node whose view of the panel it is, so that one panel of a channel sets and sends each channel's parameters — and a
  control without one acts on the device itself, as those saved before panels had views do. `midiDevice.panelValues`
  takes `node`
  too, the view whose values are wanted: a panel that the node has shows its values, and the others as their own nodes
  show them. The event `midiDevice.controlChanged` names the view as `node` when it isn't the panel's own, and panels
  and controls move together as they do anywhere else. Snapshots keep a shared panel as its own node shows it.

- **Device Panel sections** (p. 1116). The inspector of a MIDI track with a device and the mixer's strips (hidden there
  until Set up Window Layout shows it) have the section `devicePanel`, which `ui::DevicePanels` fills: a list of the
  device's panels, No Panel at first, a panel of a node shown as "Node / Panel", the panel chosen with its controls, and
  Open Device Panels, which opens the device's window on the chosen panel; Ctrl/Cmd-click on it opens a menu of all the
  device's panels, named with their nodes, and picking one opens the window on that panel. A panel of identical nodes
  shows as its own node sees it, and each panel that its subpanels embed as the node that they name sees it, with that
  node's range, value, channel for a send and `node` in the event, as the panel window shows and sends it. The choice is
  the user's for
  the device (`ui.devicePanels`), so both sections show the same panel. The area the panel's objects are placed on is
  the panel's size when it has one, so that a panel wider than the section scrolls its list of controls, and clips the
  objects at it; without a size it keeps the controls that have no place flowing and wrapping as before.
- **Building panels** (MIDI Devices pp. 9–12, 18–20). The panel window's New Panel adds a panel to the chosen node, of
  the general size, 352 by 352 dp, without controls, named "Panel" (numbered when that name is taken); Edit Panel and
  Remove Panel work on the panel shown and are disabled without one, and Edit Panel opens the Edit Panel window
  (`resources/ui/midi-panel-editor.rml`, the Lua function `gnubase.ui.openPanelEditor{device, panel}`; New Panel opens
  it too) on it: the panel's name, node, MIDI channel, width and height, an edit area that shows the panel at its size
  with its objects at their places, and below it a row for each control — the Control Parameter Assignment — with its
  name, kind, controller, min, max and default, or for a background its color; a double click on an object opens its
  row. The Node list reassigns the panel to another node or to the device itself. All Templates lists every panel of the
  device by node and name; choosing one opens that panel in the window, keeping the cut or copied objects for pasting
  and the working copy of every panel edited since the window opened, so switching away and back loses no change. Add
  Control adds an object of the kind chosen beside it ("Control N", with the lowest controller number from 1 that the
  panel's controls don't use) at a free place; Remove takes the selected objects out. A control's row for the kind
  subpanel lists the panels that it can embed, those of the nodes below the panel's own, and a subpanel is not resized:
  it takes the size of the panel it embeds, and when no panel lies below the panel's node, Add Control says so. A
  control whose kind changes takes the new kind's row and size at once, and Apply writes the new kind: a subpanel
  embeds the panel that its row names and has no size, controller, range or parameter of its own. The edit area clips
  its objects at the panel's size, so that one larger than the panel — the embedded panel's, for a subpanel — doesn't
  lie over the rows and the buttons below and take their presses. A control of a panel made before places were a thing
  has no place; the Edit Panel window gives the panel's controls without one places, one after the other in rows, when
  it loads the panel. In the edit area a click selects an object, Shift-click adds to or takes from the selection, a
  drag over an empty place selects the objects it covers, and Ctrl/Cmd+A selects all; a drag moves the selected
  objects, the arrow keys move them one dp, ten with Shift, and with Use Raster on the moves snap to the raster (5 dp
  by default); the handles at a selected object's corners resize it, and resizing one of several selected objects makes
  them all the same size; the context menu aligns them left, center, right, top, middle or bottom, spaces them evenly
  horizontally or vertically, sends them to front or background, and cuts, copies, pastes and deletes them. Apply writes
  every panel changed in the window, with the current one, in one `midiDevice.set`, which refuses what isn't valid (the
  window shows why and changes nothing); the panel window follows the change. Numbers that aren't whole are refused
  before the call. The window works on copies until Apply, and doesn't follow other changes to the setting.
  Test Template makes the panel live in the edit area (MIDI Devices pp. 12, 18, 22): its controls become widgets at the
  values that the views of the panel have (`midiDevice.panelValues`), each sending its value with
  `midiDevice.sendControl` on its panel's channel to the device's output when it moves, a switch its `min` or its `max`,
  and a subpanel shows the objects of the panel that it embeds as the node that it names sees it (pp. 19–20), its own
  values and channel in that view. The panel says so when the device has no output. While it is live, objects can't be
  edited: the edit area takes no selection, no drag, no resize, no marquee and no key commands, and Add Control, Remove,
  To Front and To Background are disabled. It plays the panel as it was applied, since its changes wait for Apply: a
  control added since then sends nothing ("no control"), and one whose controller changed sends the
  controller that the device has. Test Template off brings the objects back as they were, with the values the
  device kept, so that a move in it can be stored as a snapshot (pp. 21–22).
  A panel's background picture (MIDI Devices p. 12): Import Bitmap in the edit area's context menu opens the OS's
  file dialog for a PNG or BMP picture and imports it with `midiDevice.importBitmap`, which copies it into the folder
  "MIDI Device Bitmaps" beside the user settings under the name of its bytes, sixteen hexadecimal digits of an FNV-1a
  hash and the format's extension, so that the same picture is kept once and no picture overwrites another. The
  command refuses a file that Kuhbeat doesn't read as a picture, one larger than 4 MiB and one whose side is beyond
  8192 pixels, and nothing is copied then. The panel keeps only the picture's name (`bitmap`) and the name of the file
  it came from (`bitmapName`), which the window shows; `midiDevice.bitmaps` lists the folder and each picture by the
  name that a panel of the device shows it by, by the names that the imports gave them, so that a file of another
  name in that folder is the user's and stays out. A double click on the panel's background opens those pictures, Select
  Resource, to choose another one, or None, and the choice waits for Apply like the panel's other changes. The edit
  area, the panel window and the Device Panel sections draw the picture across the whole panel behind its objects, and
  read the pictures again when the device's panels change, so that a picture that comes in shows there at once; a
  picture that the folder no longer has is an empty background with the panel's border, and nothing says why. Unused
  pictures are never deleted.

- **The device structure** (MIDI Devices pp. 7–9). A device's `nodes` (`midiDevice.set`, kept when left out) are a flat
  list of nodes by `path`, `/` between nested ones, whose parents are nodes too; the empty path is the device itself.
  A node has a MIDI `channel` (its parent's when left out, 1 without any), `variables` (whole numbers by name, which
  count for the nodes below it too) and `parameters`: each a name, a range (`min` 0, `max` 127), a `default` (`min`)
  and either the `controller` it sends on the node's channel or `sysex`, the name of a SysEx message of the device.
  With `sameAs` a node shares the parameters of another one, with variables, a channel and values of its own: these are
  the reference's identical channels and the subnodes that Create Multiple makes. `midiDevice.setParameter` sends a
  parameter's value to the device's `output` and keeps it until GNUbase quits (`midiDevice.parameterValues`);
  `midiDevice.parameterMessage` returns the bytes without sending them. The code is
  `src/engine/midi/deviceparameters.cpp` (schemas, checks, messages) and `src/engine/audio/midiportsdevices.cpp` (values
  and commands).
- **SysEx parameters** (pp. 23–32). `sysexMessages` are messages by name: `bytes` from F0 to F7, at most 32 as
  `audio::MidiMessage` holds, `checksum` `roland` for Roland's in the byte before F7, over the bytes from `checksumFrom`
  on (5: after manufacturer, device, model and command, for models with a longer id set it), and `values`, the bits that
  parameters define: `byte`, where the lowest bits go, `bits` (7), `bitsPerByte` (7; the higher bits go into the bytes
  before, or after with `lowFirst`) and `bitOffset` (0). That covers the reference's Normal and Generic value types; two
  values can share a byte but not a bit, and the bits of a byte that no value has stay as in `bytes`. A parameter's
  `values` are a formula for each: whole numbers, variables, `channel` (1 to 16), parameters of the node by name (at the
  value they have) and `x`, the parameter's own value, with `+`, `-`, `*` and parentheses. Without a formula the last
  value is `x` and the others are 0. A name that isn't there yet is accepted, as in the reference, but sending fails,
  as it does for a result that the value's bits can't hold; the parameter then keeps its old value.
- **Controls with parameters** (pp. 10–11). A panel's control has a `parameter` and its `node` in place of a controller
  and a range. Controls with the same one move together: `midiDevice.controlChanged` comes for each.
  `midiDevice.set` refuses a control whose parameter isn't there.
- **Snapshots** (pp. 21–22, 35). `midiDevice.storeSnapshot` keeps the values that the parameters, and the controls with
  a controller of their own, have now, or with `node` only those of the parameters in and below a node (a channel's
  snapshot), as one of the device's `snapshots`; `folder`, a path with `/` between nested folders as a patch's folder,
  puts it in a folder, and without it the top level is meant. A folder and a name together identify a snapshot, as
  folders and names identify files, so the same name can be in different folders: storing replaces only the snapshot of
  the same folder and name, and never one in another folder. `midiDevice.recallSnapshot` takes `folder` too and sets and
  sends the snapshot's values; without it the top level is meant, and when the name is only in folders the error names
  them. A value that has left its range since is left out, and when a formula fails, nothing is sent and every old value
  stays. The reference decides once, when a device is made, whether it can have snapshots; GNUbase's always can. The
  panel window's first row lists them sorted by folder, the stored order within one, "Folder / Name" for one in a
  folder: choosing one recalls it, the plus button stores one with the name typed (a path such as `Drums/Loud` or
  `Drums / Loud` puts it in folder Drums, spaces around the slashes trimmed and empty parts gone, and a name left empty
  is numbered within its folder), the minus button removes the one chosen. The snapshot that shows as chosen and the
  numbering go by folder and name. After a control moved, here or elsewhere, it shows No Snapshot, as it does when
  recalling fails. `midiDevice.set` keeps snapshots unique by folder and name.
- **The Device Structure window** (pp. 7–8, 28–32): the panel window's Edit Device opens it
  (`resources/ui/midi-device-structure.rml`, the Lua function `gnubase.ui.openDeviceStructure{device}`). Its tree has
  the nodes with their parameters, and beside it are the properties of the one selected. Add Subnode and Add Parameter
  add to the node selected, Remove, or Delete or Backspace in the tree, removes the selection (a node with what is below
  it; parameters that others share stay with them), and Move takes a parameter to another node, where the reference
  drags it. Create SysEx gives the parameter a new message, whose bytes are typed as hexadecimal numbers and whose
  values are rows below them; Message shows what the parameter sends since the last Apply, or why it can't. Unlike in
  the reference, a message can be edited later, for every parameter that sends it; Apply drops messages that none sends.
  Create Multiple makes the selection once for each value of a variable's range: nodes that share the parameters, each
  with its value of the variable (or its MIDI channel, for the variable `channel`), but without the subnodes, which only
  the first keeps, or parameters in whose formulas the value replaces the variable. Panels' controls and snapshots
  follow nodes and parameters that are renamed or moved here, and snapshots lose the values of those removed. A panel of
  a node follows its new path when the node is renamed or moved, and a panel whose node is gone is refused as it
  applies. Snapshot stores a snapshot of the selected node with `midiDevice.storeSnapshot` `node`, or of the whole
  device for the root, with the name typed as in the panel window; a node added here has to be applied first. Like the
  Edit Panel window, whose rows assign a parameter to a control (Parameter), it works on a copy until Apply.

The track list's MIDI-only `output` control offers installed devices in Output Routing (p. 1113), alongside ports and
instruments. A device choice uses its configured output and patch names; Shift+Alt routes the selected MIDI tracks in
one undo step when the row whose chooser is used is selected; an unselected row is routed alone, as in the mixer
([midi-output.md](midi-output.md)). `tests/tracklist_tests.cpp` covers these choices, their patch list, missing devices
and undo.

## Not yet

- Preset events other than bank select MSB and LSB and program change (p. 1112), and the reference's other device
  scripts (XG and the instruments').
- More of device panels (pp. 1115–1117, MIDI Devices pp. 7–35): Depth Focus, the red rectangle around the level that is
  edited, which needs the edit area to show the objects of the panels that subpanels embed first (MIDI Devices pp. 12,
  20); PSD pictures as backgrounds, which the decoder that draws track pictures doesn't read (p. 12; PNG and BMP are
  in); a picture of a panel that a subpanel embeds, which the panel that embeds it doesn't draw yet, neither live nor
  in the panel window and the sections (p. 12); and the MIDI Device Automation track that Write Automation writes from
  the panel, which waits for the automation write modes; and a snapshot's values for the controls of a shared panel in
  each node's view, which it keeps and recalls as the panel's own node shows them, and which the panel window holds for
  every view that an event can name, also of a panel that it doesn't show, so that a recall leaves the snapshot chosen.

## Checks

- `tests/deviceparameters_tests.cpp`: parameters sending controllers and SysEx messages with formulas, variables, shared
  parameters and Roland's checksum to the device's output, values over several bytes and several in one, everything that
  `midiDevice.set` refuses, controls with one parameter moving together, snapshots stored in folders, replaced and
  recalled, the same name in two folders stored, recalled, replaced, removed and carried by Export Setup and Import
  Setup without touching the other, and Export Setup writing all of it. `tests/mididevices_ui_tests.cpp`: the Device
  Structure window building nodes and SysEx parameters with Create Multiple, assigning one to a control, storing
  snapshots of the device and of a node (and refusing a node not applied yet), the panel window's snapshots' row (also
  with folders, the same name in two folders, sorting, spaces around the slash and numbering within a folder, moves
  elsewhere, recalls that fail and another device, and a recall of identical channels with values of their own, of two
  panels of nodes that share nothing, and of a channel whose view the window doesn't show, after each of which the
  snapshot stays chosen), an Apply that is refused after a Remove, and nodes and parameters renamed, moved
  and removed, which controls and snapshots follow.
- `tests/deviceparameters_tests.cpp`: a panel embedding the panel of a node below it as a subpanel, which keeps the
  panel it embeds and its place and has no value of its own, the embedded panel's control sending on the embedded
  panel's channel, a panel that the device doesn't have, one of the same node or of a node above, a subpanel without a
  panel, with a controller or with a size, and a panel named on a control that isn't one all refused, a subpanel's
  `panel` that a number or an empty string is refused for by the schema, and Export Setup and Import Setup carrying a
  subpanel. `tests/mididevices_ui_tests.cpp`: the Edit Panel window adding a subpanel and writing the panel that it
  embeds, a panel that has one coming back with it, moving another object and leaving the subpanel as it is, a knob
  changed to a subpanel and its size gone, that changed kind written by Apply, an embedded panel larger than the panel
  that embeds it clipped in the edit area and saved by Apply, a renamed panel that the panels embedding it follow, two
  panels that take each other's names in one Apply renaming an embedded panel once, Add Control without a
  panel below the node, the section of a panel whose object follows a subpanel with each object under its own panel and
  the embedded panel's change showing, the panel window showing an embedded object at the subpanel's place and
  sending on its own panel, and a panel without a width and height showing its placed control in the section and in
  the panel window, which takes a click and the key after it and sends.
- `tests/deviceparameters_tests.cpp`, `tests/mididevices_ui_tests.cpp` (a panel of identical nodes): a panel of a
  channel sent for the view of each channel that shares its node's, on that channel and with its parameter values,
  without a node for the panel's own, a control with a controller of its own per view, the views' values, a control
  that names its panel's node acting on the node whose view the panel is shown for and, without a node of its own, on
  the device's own parameter, a move on the panel of the device itself announcing one event, without a node, a node
  the device doesn't have and one that shares nothing with the panel's refused, a subpanel's node accepted for a node
  that shares the embedded panel's and refused for another, for one the device doesn't have and for one that isn't
  below the panel's node, Export Setup and Import Setup carrying it, the panel window listing a shared panel for the
  node chosen, showing its value and sending in its view, and Apply in the Edit Panel window writing the subpanel's
  node, which its row lists once per channel, and the channel's control with its parameter and that node.
- `tests/deviceparameters_tests.cpp`, `tests/mididevices_ui_tests.cpp` (panels of nodes): a panel's node accepted and
  one that the device doesn't have refused, Export Setup and Import Setup carrying it, the panel window's node list
  showing a node's panels, New Panel assigning the chosen node, the Edit Panel window's Node list reassigning the panel
  and All Templates opening another panel while keeping the working copy of each edited panel, Apply writing every
  edited panel in one `midiDevice.set`, a node renamed in the Device Structure window taking its panels' node paths
  along and the node that a subpanel names, Ctrl/Cmd-click on Open Device Panels opening the panel browser menu that
  opens the chosen panel, and Open Device Panels opening the panel chosen in the section.
- `tests/deviceparameters_tests.cpp`, `tests/mididevices_ui_tests.cpp` (the pictures of panels): a PNG and a BMP
  imported under the name of their bytes, the same picture from a file of another name kept once, a PSD, a text file,
  a picture beyond 4 MiB, one of the 12 byte header of Windows 2, one whose height is 0x80000000 and a file that
  isn't there refused with nothing copied, `midiDevice.bitmaps` listing the folder and each picture by the name its
  panel shows or its own and leaving out a file of another name that the user put there, a panel taking a picture
  with the file's name to show, a name with a folder part and a name without a picture refused, Export Setup writing
  each picture once as base64 and Import Setup writing those of the devices that it installs into another settings
  folder beside the pictures already there, the pictures of the devices that it leaves out staying out, the files of
  one that the folder lost left out of the setup and the panel keeping its name, and a setup's picture checked as an
  import checks one. The Edit Panel window's Import Bitmap, through the context menu's item and the OS's file dialog,
  makes the picture the panel's background, a double click on the panel's background lists the pictures by their
  names and replaces the editing page, None takes the picture away and Apply writes it, the panel window that stays
  open follows the picture and the section draws it behind the objects, and a picture that the folder no longer has
  draws nothing and says nothing.
- `tests/mididevices_ui_tests.cpp`: New Panel, Add Control, Edit Panel, Remove and Remove Panel writing a device's
  panels, the controls' fields lining up with their column headers, and what the Edit Panel window refuses (a number
  that isn't whole, a name used twice, a panel renamed elsewhere); the Output chooser assigns the selected device's
  port, displays its name, retains an unavailable port and restores its name after reconnection; another device's output
  shows when it is selected, external edits update it, and without a device it is disabled. `tests/inspector_tests.cpp`
  covers choosing an installed device in Output Routing and the resulting patch list, including Shift+Alt and undo.
  The Device Panel sections of the inspector and the mixer: none without a device, the panel chosen with its controls,
  their moves and another client's in both and in the device's window, each embedded panel of a shared node sending on
  its own channel and showing its own value, and a panel that goes.
- `tests/automation_tests.cpp`: newer automation arriving while the old graph still plays does not consume a new MIDI
  destination; its patch and controllers go out when the graph changes destination, while stopped and playing.
- `tests/midipatches_tests.cpp`: installing a GM device and an empty one, a taken or empty name refused, removing,
  patches edited and a broken one refused with `settings.set`; a MIDI track's program, bank and device set, refused on
  an instrument track and out of range, saved and loaded, undone; and a patch selected reaching the instrument
  (`midi.capture`) as bank select MSB and LSB and program change, at once while stopped, again when playback starts, the
  program change alone without a bank, nothing without a program, and a device's patch; stopping after a part's program
  and controllers without resending the track's values, Return to Start resending them, rerouting while stopped and
  playing, loading ignoring program and bank on non-MIDI channels, the device bank limit checked, and `midiDevice.set`
  replacing banks, empty lists and a bank's empty and nested folders without changing other devices or accepting missing
  devices or malformed banks; `midiDevice.export` writing a setup, with its banks' folders and its panels with
  their sizes, places, backgrounds and colors, that `midiDevice.readSetup` lists without
  installing and `midiDevice.import` installs, chosen devices or all, refusing
  taken names, names the file doesn't have, files that are missing or aren't setups, broken patches and controls and a
  device twice. On a MIDI track's channel ([mixer.md](mixer.md)): the patch, MIDI volume and pan going out on it and
  again on another; its parts', automation's (a controller, pitch bend and channel pressure) and input's events (notes,
  controllers, pitch bend, pressure and program changes) on it, a held key's note-off on the channel its note-on went
  to, and Any keeping theirs; a drum sound's own channel; sound slots' output events in playback and from remote
  triggers (key switches with and without latch, program changes), a selected slot going out again on a new channel and
  back to Any, and one with a channel of its own staying there; a send before the MIDI modifiers getting the input
  there, through the drum map (a drum sound on Any and one with a channel of its own), Live Input and the slot that the
  remote triggers selected, without the trigger, also once it starts to play again after the trigger, with the map's
  slots changed before, and while a trigger without latch is held, whose release brings the default slot back there too;
  and automation lanes of one controller playing there side by side: of two, only the one whose latest point lies latest
  sending where playback starts or locates; two lanes of the MIDI volume, the first sending the channel's before its
  first point and in its gaps, the second nothing; every point sent, also one that repeats its lane's value, and the
  value a lane's last point left standing in its gap sent again at a locate, also past two lanes that end at one
  position, where the second one's terminator wins; a point that a gap follows, a terminator that repeats its lane's
  value and the lanes' last points with virgin territory, each sent when played through and again at a locate past it;
  and at a cycle jump the value of the lane whose point lies latest.
- `tests/mididevices_ui_tests.cpp` drives the app with `ui::Automation`: the inspector choosing a program and typing a
  bank, then with an installed device its patches by name, the bank row gone, the track's own patch listed, a patch
  chosen and a removed device shown as not installed; the track list's Programs on a MIDI track choosing a program that
  keeps the bank, then a device's patch by name, and on an instrument track its instrument's programs, showing the one
  the instrument's parameters have and the current one again when No Program is chosen; the MIDI device manager
  installing a GM device with its bank, folders and patches, defining a new one, refusing a taken name, removing the
  selected device and closing; following external installs, settings edits and removals while preserving selection,
  closing and reopening, interleaved folders shown once with all their patches, and Enable Edit creating, renaming and
  removing banks, folders and presets, editing program, optional bank and folder, escaping names, Backspace removal,
  adding a preset range from a template, and refusing invalid numbers or an overflowing range without changing settings;
  New Folder making empty and nested folders with unique names, a renamed folder taking its subfolders along and
  refusing `/`, a preset added in a nested folder, presets dragged onto another bank, onto a preset and onto a folder, a
  folder removed with what is inside it, and a drag without Enable Edit moving nothing; Export Setup writing every
  device into the file chosen and Import Setup offering the file's devices, the installed ones unchecked, installing the
  checked ones and showing why a taken name installs none; Open Device showing a device's panel with a knob, a fader, a
  switch, a label and a data entry field, the knob's Up key, the switch and a value typed sending their controllers on
  the panel's channel to the device's output (a dummy loopback), the panel saying so and sending nothing once the device
  has no output, another panel chosen, none once the device's panels are gone, and Edit Panel and Remove Panel disabled
  without a panel; snapshots stored with a folder path typed as their name list sorted by folder as "Folder / Name",
  with spaces around the slash trimmed and unnamed ones numbered within their folder. The Edit Panel window's edit area
  (New Panel opens it too) shows the panel at its size with its objects at their places, the background behind them, and
  adds objects of the kind chosen beside Add Control, moves them by drag and by the arrow keys one dp, ten with Shift,
  snapped to the raster with Use Raster on, resizes them with their corner handles, aligns and spaces them evenly from
  the context menu, sends them to front or background, cuts, copies, pastes and deletes them, and Apply writes all of
  it, a click on an empty part of the edit area selecting nothing and taking the objects' class and handles away, the
  panel's size and its backgrounds' colors included, refusing a number that isn't whole; the device panel's window
  follows with the objects at their places. Test Template makes the panel live: its controls are widgets at
  the values the device has, at their places, a control that moves sends on the panel's channel to the device's
  output, a drag on it moves its value and not the object, the toolbar's tools that change objects are disabled, the
  panel says so when the device has no output and sends nothing, Test Template off brings the objects back, and a
  subpanel of a shared node shows each of its views' values and sends in them.
- `tests/midioutput_tests.cpp`: `midiDevice.sendControl` sending a panel's controls to the device's output on the
  panel's channel, nothing without an output, the values the panel keeps, refusing values outside the range, a switch's
  values between its two, and panels and controls the device doesn't have; `midiDevice.set` keeping panels when left
  out, removing them with an empty list, and refusing two panels or controls of one name, a default outside the
  range, a switch's default between its min and its max, a background with a controller, a background's color
  that isn't #rrggbb, and a panel's size or a control's place outside its range; a background sends nothing, and
  midiDevice.panelValues has no value for it. `tests/localizeddialogs_ui_tests.cpp` audits the MIDI device
  manager, Import MIDI Devices and Device Panel in pseudo mode, with device, bank, patch, port and panel names as user
  data.
