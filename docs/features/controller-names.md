# Custom names for MIDI controllers

MIDI controllers can have names of their own, as an instrument or a hardware device calls them: CC 1 "Vibrato", CC 74
"Filter Cutoff". The reference manual doesn't have this (#1870); it extends the MIDI Controller Setup (pp. 1159-1165)
and is kept to what that dialog, the lanes and the lists already show.

## In the engine

`src/engine/midi/controllernames.h` holds the names and their lookup, shared by the engine commands and the UI.

- **Kinds.** `controller` (CC, number 0-127), `registered` (RPN) and `assignable` (NRPN), both 0-16383 (bank * 128 +
  index), as `controller.add` names the types.
- **Global names** are the user setting `midi.controllerNames`: for each kind an object of names by number (a decimal
  string), such as `{"controller": {"1": "Vibrato"}}`. They belong to the user, not to a project, so a project opened
  without names, or on another machine, shows the standard ones; projects keep working where the names are missing.
- **Names of a MIDI device** ([midi-devices.md](midi-devices.md)) are the optional `controllerNames` of its entry in
  `midi.devices`, in the same shape: the same CC can have different names on different instruments. `midiDevice.set`
  takes `controllerNames` (replaces them, kept when left out, an empty object takes them away), and Export Setup and
  Import Setup carry them as `<ControllerName kind number name>` elements of the device. The track whose MIDI channel
  names a device (`channel.set device`) uses that device's names.
- **Lookup order** (`midi::controllerName`): the device's name, else the global name, else the standard name, else none.
  Standard names are those the MIDI specification gives CC 1 (Modulation), 7 (Volume), 10 (Pan), 11 (Expression), 64
  (Sustain) and the registered controllers 0-6 (Pitch Bend Sensitivity, Fine Tuning, Coarse Tuning, Tuning Program
  Change, Tuning Bank Select, Modulation Depth Range, MPE Configuration). Values in the settings that aren't names are
  ignored, so that a settings file from another version can't break a lookup.
- **Labels** (`midi::controllerLabel`) are the name with the number, "Vibrato (CC 1)", "Drive (NRPN 1/1)", and only the
  number, "CC 5", for a controller without a name.

| Command | What it does |
|---|---|
| `midiController.names` | Lists the controllers that have a name (the standard ones too) for `device` or globally, with `name`, `label`, `standard` and `source` (`device`, `global` or `standard`) |
| `midiController.setName` | Names a controller, globally or, with `device`, for an installed MIDI device; surrounding spaces go, an empty name is refused |
| `midiController.resetName` | Takes the custom name of the controller away, in the same scope, so that the standard name (or the global one, for a device) shows again |

Each announces `settings.changed`, so the UI follows; MCP and Lua get them from the command registry.

## In the UI

`src/ui/controllernames.h` (`ControllerNames`) follows `midi.controllerNames` and `midi.devices` through
`settings.changed` and answers labels for a controller type, number and MIDI device name; the views below use it and
show the names at once when they change.

- **MIDI Controller Setup** (`resources/ui/midi-controller-setup.rml`): a Name field and Reset for the selected
  controller (a row of either list, CC, RPN or NRPN), and Names for, which chooses Global or one of the installed
  MIDI devices. The lists show the names of the chosen scope and Search finds them. OK sends only what changed, with
  `midiController.setName` and `midiController.resetName`; Cancel keeps all names.
- **Controller lanes**: a lane's header and the lane menus (the controllers that have a name, standard or custom, are
  listed at the top; the Continuous Controllers submenu has all of them) show the label, by the names of the MIDI
  device of the active part's track. The key editor's info line's Type field shows it too.
- **List editor**: the Type column of a controller event shows the name the user gave it instead of "Controller",
  "Registered" or "Assignable"; the row's tooltip is its label for every controller.
- **Inspector**: the Note Expression rows and the Input list (and with them MIDI learn, which picks the learned input)
  show a name the user gave a controller, by the selected track's MIDI device; controllers without one keep "CC n".

## Tests

`tests/controllernames_tests.cpp` (engine): standard names and reset, global and device names, a device name
overriding the global one for that device only, the settings round trip and Export Setup / Import Setup.
`tests/controllernames_ui_tests.cpp` (app): the names in a controller lane and its menus, in the list editor and the
inspector, the MIDI Controller Setup's Name field, and the dialog's pseudo-mode audit.
