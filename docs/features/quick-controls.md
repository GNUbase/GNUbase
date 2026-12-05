# Quick controls

Track quick controls (#195, reference manual pp. 1007–1013, 1088–1090): eight slots on a track, each assigned an
automatable parameter of the track's channel, for quick access in the inspector and, later, the mixer, and for remote
control. Assignments are saved with the project.

- **Slots.** A track with a channel — audio, MIDI, instrument, group, effect and VCA tracks — has 8 quick control
  slots (`g_maxQuickControls`), each holding the automation target of the assigned parameter or nothing
  (`Track::quickControls`). Tracks without a channel (folders without a group channel, marker, ruler and the other
  special tracks) have none.
- **Commands.** `quickControl.list` returns a track's slots: each with its index (`slot`, 0 to 7) and `target` (the
  target as `parameter.list` names it, or null), and an assigned one also with the parameter's name, range, default,
  unit, whether it is stepped, its options, and its current value and display text. `quickControl.assign` assigns a
  target to a slot — it must be one of the track's channel's parameters, as `parameter.list` lists them — or null to
  remove the assignment (No Parameter, p. 1010); one undo step, emits `track.changed`. `quickControl.set` sets the
  assigned slot's value from `value` or `text`, exactly as `parameter.set` does for the track's channel, including the
  link group pass-on; one undo step, and refused while the slot is empty. `quickControl.clear` removes all assignments
  (Remove All QC Assignments, p. 1010); one undo step.
- **Files.** The assignments are in the track of `project.get`, and in the project file's GNUbase entry
  (`gnubase.json`), as an array of 8 targets or nulls. Files from before them have none; an entry whose type this
  build doesn't know, e.g. from a newer one, leaves its slot empty. A target that no longer fits the channel, e.g. a
  plugin parameter whose plugin was removed, lists with its target but no value, and `quickControl.set` refuses it.
  Duplicating a track (`track.duplicate`) gives the copied plugins new slot ids and remaps the quick controls' plugin
  targets to them, as it does the automation lanes'.
- **Presets.** The user's own quick control presets (pp. 1011, 243–244) keep a track's 8 assignments for any track
  and project, in `quick-control-presets.json` in the settings folder (`engine::RulePresets`, as the fade and project
  rule presets), so they come back when GNUbase starts again; factory presets are not there yet (see Not yet).
  `quickControl.savePreset` saves a track's assignments under a name, replacing a preset of that name, and changes
  nothing in the project, so it is no undo step; a plugin target names its insert by position on the channel
  (`insert`, 0 the top one) and its plugin (`plugin`, e.g. `builtin:gainPan`) instead of the slot id, which only fits
  its own project; an instrument target names its instrument (`instrument`) and a MIDI effect target the effect in
  its MIDI slot (`effect`), and one whose plugin, instrument or effect is gone is saved as an empty slot.
  `quickControl.loadPreset` replaces all 8 slots of a track with the preset's in one undo step: a slot gets its target
  if the track's channel has that parameter, a plugin target the slot at that insert position if it holds the
  preset's plugin, an instrument target only with the preset's instrument and a MIDI effect target only with the
  preset's effect in that MIDI slot, and is left empty otherwise (a MIDI track keeps only Mute, a track without that
  plugin, instrument or effect no parameter of it, since another processor's parameter ids mean other parameters, as
  when pasting automation). `quickControl.presets` lists them, with the
  file's problems, such as a preset this build can't read, which is skipped and stays in the file;
  `quickControl.removePreset` removes one. `quickControl.presetsChanged` announces the presets' names.
- **Inspector.** The Quick Controls section (`[section=quickControls]`, pp. 1007–1010) shows a row per slot: a
  drop-down list of the track's parameters (No Parameter first) for the assignment — the list has a width of its own,
  so that its selected text shows on one line — and the value, a drop-down list of the options for a stepped parameter
  or a value field for the others. A drag, wheel turns or a held arrow key on the value are one undo step. A right
  click on the section header opens its context menu with Remove All QC Assignments. The section is unavailable on
  tracks without a channel. The slots and the parameter list are read with `quickControl.list` and `parameter.list`
  whenever the track shown or the project read changes, so another client's changes show.

## Not yet

QC Learn Mode (assign a parameter by moving its control, p. 1009); the Presets submenu of the section header's context
menu, with Save Preset and the presets to load (p. 1011), over `quickControl.savePreset` and `quickControl.loadPreset`;
factory quick control presets, renaming presets and resetting them to the default assignments (pp. 243–244); track
presets carrying the assignments (p. 243); assigning another track's automatable parameters (the VST Mixer
folder, Ctrl+click, p. 1012) and showing automated assignments; the Read/Write buttons in the section (p. 1007);
assigning effect parameters from a plug-in panel's right click (p. 1009); the automatic assignment to an instrument,
sampler or drum track's parameters (p. 1007) and Get Default QCs from Plug-in (p. 1010); the Quick Controls section in
the mixer (p. 495); global (VST) quick controls (pp. 1089–1090); and remote control: connecting a MIDI controller to
the slots (pp. 1088–1090, saved globally, with pick-up mode), which needs the MIDI remote setup.

## Checks

- `tests/quickcontrols_tests.cpp`: `quickControl.list`'s 8 empty slots, tracks without a channel refused, and the
  assignments in `project.get`; `quickControl.assign` of fader, strip, mute and instrument parameters, the refusals
  (slot out of range, unknown target, a target the channel lacks, a key that doesn't belong to the target's type), a
  replaced and a cleared slot, undo and redo, and the `track.changed` event to every client; `quickControl.set` by
  value and text, stopped at the range, stepped parameters rounded and set by an option's name, the channel's value
  changed, one undo step, and the refusals (empty slot, slot out of range, value and text at once, text that isn't a
  value); `quickControl.clear` in one undo step; the assignments saved with the project, in `projectFromJson` and
  `project.save`/`project.load`, files from before them and with an unknown target type; and duplicating a track
  remapping a plugin parameter's quick control to the copied slot, which `quickControl.set` then changes on the copy
  only; the presets saved from one track (no undo step, `quickControl.presetsChanged` with the names), with a plugin
  target by insert position and plugin and one whose plugin is gone as an empty slot, loaded onto another audio track
  (with one insert, with two, and with another plugin at that insert) and a MIDI track in one undo step, removed, the
  refusals (unknown preset, empty name, unknown track), and kept in the settings folder for the next
  start, with a preset this build can't read skipped; an instrument and a MIDI effect target saved with the test
  synth and the arpeggiator, loaded onto a track with those and left empty on one with the sampler and a transformer,
  and a file's target that doesn't name its instrument skipped.
- `tests/quickcontrols_ui_tests.cpp`: the inspector's section assigns Volume and Mute to slots from the drop-down
  lists, the value field and the options list change the parameters (one undo step, undo takes it back), No Parameter
  and Remove All QC Assignments from the section header's context menu clear the slots, the section is unavailable on
  a marker track, assignments and values from another client show, and every assignment list's box is at least as
  wide as its selected text needs on one line.
