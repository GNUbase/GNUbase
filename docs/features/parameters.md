# Parameters

Listing, reading and setting a channel's automatable parameters by value or display text (#30).

- **Parameters** are what automation lanes can target and what has a static value: on channels with audio the fader's
`volume` (dB, from -144 to the project's `maxVolume`), `pan`, `panLeft` and `panRight` (-1 to 1; see
[mixer.md](mixer.md)), audio send levels (`sendLevel`, `number` 1-16, in dB; [routing.md](routing.md)), `mute` (0 off, 1
on: the mute button, stepped; also on MIDI tracks, where its automation silences the track's notes and controllers,
[automation.md](automation.md)), on instrument tracks the parameters of their built-in instrument
([processors.md](processors.md)), on channels with audio the channel strip's sections (`{"type": "strip", "parameter":
0}` is the pre gain; [channel-strip.md](channel-strip.md)), and the parameters of the plugins in the slots: the built-in
ones, and those a plugin reported when the engine made it (`plugin.parameters`, [automation.md](automation.md)). The
sections' values are the channel's `pre`, `eq` and `strip` settings, which `parameter.set` and `channel.set` both
change. MIDI channels have only `mute`: their volume and pan are MIDI controllers (`channel.set` `midiVolume` and
`midiPan`). A built-in plugin's static values are the values set, then those of its state (a project's `Slot::state`),
then its defaults.
- `parameter.list` returns a channel's parameters, `parameter.get` one of them, named by the same `target` object
  `automationLane.add` takes (`{"type": "volume"}`, `{"type": "instrument", "parameter": 1}`). Each comes with its
  range, default, unit, whether it is stepped, the names of a stepped parameter's values, its `module` (the group path a
  plugin reported for the parameter, empty for the others), its static value and its display text. For a parameter a
  plugin reported, its `unit` is the unit the plugin reports (VST3's `ParameterInfo::units`, e.g. `dB`; empty when the
  plugin gives none) and is metadata only, since the value stays 0 to 1: the text comes from the plugin's
  `Params::paramValueToText` when it converts the value, and from the generic number text, without the unit,
  otherwise.
- `parameter.set` takes a `value` or a `text`, one undo step, and `linked` (true by default). Text is the name of one of
  the parameter's options, or a number optionally followed by the unit, in any case and with any spacing (`"-6 dB"`,
  `"2.5s"`, `"rms"`); for a parameter a plugin reported, the plugin's own `Params::paramTextToValue` is tried first,
  then the generic number and unit text. Values beyond the range stop at its ends; stepped parameters round to their
  steps (whole numbers, or the step count's values when it has one). Display text is the option's name, or the number
  with two decimals (whole for stepped parameters) and the unit, the same in every locale (`processors::valueToText` and
  `textToValue`, which the built-in plugins use as well), or the plugin's `Params::paramValueToText` for a parameter it
  reported. On a channel in a link group, a change of the fader's `volume`, `pan` or `mute` or of the strip's equalizer
  or dynamics goes on to the group's other channels as `channel.set` passes it on, by as much as it moved for the fader,
  the pan and the section parameters, in the same undo step, unless `linked` is false
  ([link-groups.md](link-groups.md)).
- **Plugin groups.** A parameter a plugin reported keeps the plugin's `module` path (`"Oscillators/Osc 1"`), which
  `parameter.list`, `parameter.get` and `automationLane.targets` report as `module`; `automationLane.targets` sets the
  parameter's `group` to that path when it is not empty, else to the plugin's name (the slot's name for a plugin that
  isn't built in). A built-in plugin's own parameters have no module.
- **Plugin parameter rescans.** When a slot's plugin asks the engine to read its parameters again
  (`HostParams::rescanParams`: values after a preset, value texts, infos such as names, modules or flags, or the whole
  list while inactive), the engine reads them on the plugin's main thread and re-posts the slot's list with
  `plugin.parameters` (`rescan`), so `parameter.list`, `parameter.get`, `parameter.set`, quick controls and
  `automationLane.targets` show the new names, modules, ranges, options and values without the plugin being made again.
  A rescan takes the plugin's values for every parameter, including one set with `parameter.set`, which follow the
  plugin as its own changes do, and sends nothing back to it; a parameter that modulation or a lane that plays moves keeps its
  own value unless the plugin changed it itself ([modulators.md](modulators.md)). The change is transient (not an undo step or in the
  project file), and automation lanes of parameters a plugin no longer reports are kept. A parameter list change (ids
  added, removed or reordered) applies only while the plugin is inactive. A rescan report whose plugin instance was made
  again since, such as one on its way when undo put the slot's earlier state back, is skipped so that its old values
  don't overwrite the restored ones. A rescan asked for while a preset or state load is pending waits until the load's
  job has run its finish command or failed, which brings the loaded parameters into the document or leaves the
  instance unchanged, so the report doesn't become the undo step's previous state or wait forever.
- **Plugins in slots that are off.** No block takes parameter changes to an inactive plugin, so the engine hands it the
  values set with `parameter.set` with `Params::flushParams`, as a job on the plugin job thread: its editor, its texts
  and the state it saves for a preset have them. Two kinds need more (#3001). A VST3 plugin's processor, whose state it
  is, takes parameter changes in process calls only: until its first block the adapter keeps the latest value of each
  parameter, and drops them when a state is loaded. Before it saves the state it activates the plugin and gives the
  processor the values with a process call without audio (`Vst3Plugin::giveWaitingValues`), at the sample rate and
  block size the plugin was active for last. A built-in effect gets its values from its automation lanes' static values,
  which only a block sends, so it gets them all right before its state is saved. A parameter the user changes in such a
  plugin's own editor reaches the document the same way (`HostParams::requestParamFlush`), without writing automation.
- **Undo of a hosted plugin's values** (#3029). Undoing a `parameter.set` gives the plugin the value the parameter had
  before: one set, or the plugin's own, such as a preset's or a knob's in its editor. The document keeps the latter as a
  value set (`applyReported` in `history.cpp`), as the plugin wouldn't get its own report back otherwise. Undo and redo
  change only the parameters the step changed; what the plugin changed itself of others stays, in the document and in
  the plugin.
- **Hung or failed plugins.** A slot whose plugin has failed (`PluginSlot::failed()`, e.g. a crashed or hung host)
  isn't asked for value or text conversion, so its parameters use the generic texts. When a plugin in a host process
  gets no answer to one conversion query, the rest of that command's parameters of that plugin use the generic texts
  too, without asking the plugin again, so a hung host stalls `parameter.list`, `parameter.get`,
  `automationLane.targets` and the quick control lists for at most one query deadline per command.
- **Values.** The fader's parameters are the channel's `volume`, `pan`, `panLeft` and `panRight`, so `parameter.set` and
  `channel.set` change the same values and glide over 5 ms. An instrument's values are in the channel's
  `instrumentParameters`, only those that were set; the others are at their defaults. A hosted plugin instrument's
  reported parameters use the same `instrument` targets, with the plugin's own texts and module groups;
  `plugin.parameters` names its slot by the channel's id, and its state is the channel's `instrumentState`, saved in
  GNUbase's entry and as a DAWproject instrument device's state file
  ([plugin-slots.md](plugin-slots.md#instrument-slots-73)). A channel that gets another instrument starts with none.
  Playback takes them as the static values of the instrument's automation lanes ([automation.md](automation.md)): the
  strip sends them as parameter events when they change, the processors glide to them like to any parameter change
  ([processors.md](processors.md)), and a lane that reads overrides them while it plays.
- **Programs** (reference manual p. 194). `instrument.loadProgram` loads a program of an instrument track's built-in
  instrument by name, as `processor.list` lists them with the values they give some parameters: the instrument loads it
  through the plugin wrapper's presets extension (`plugin::Presets`, [plugin-api.md](../plugin-api.md)), and the
  channel's `instrumentParameters` get its values, those at their defaults left out, replacing the values set before, in
  one undo step "Load program". The channel keeps no program name: the track list's Programs shows the program whose
  values the parameters have, and No Program once one of them changes (GNUbase's choice, so undo and files need nothing
  of their own). Among the built-in instruments only the test synth has programs so far (Pluck and Pad, for tests);
  instrument plugins' programs and presets come with them (#73, #72).
- **Files.** `instrumentParameters` is saved in GNUbase's entry of the project file, as a list of `{parameter, value}`.
  Files from before it have none. Values beyond the parameter's range, e.g. from a build that widened it, stop at its
  ends, and stepped ones round; values that aren't finite numbers, or given twice, refuse the file. Values of parameters
  the instrument doesn't have, e.g. from a newer build, and of instruments this build doesn't have are left out; a
  hosted plugin instrument's values are kept as they are, as a plugin slot's are. A hosted instrument's
  `instrumentState` is base64 in GNUbase's entry and an instrument device's state file in DAWproject files
  ([plugin-slots.md](plugin-slots.md#instrument-slots-73)). DAWproject itself has no built-in instruments, so other
  applications don't see them.

## Checks

- `tests/parameter_tests.cpp`: the channel's parameters and their ranges, defaults, units, options, values and display
  texts; `parameter.set` by value and text, its clamping, step rounding and single undo step; the channel strip's
  parameters; instrument parameters, programs and files; built-in plugin parameters and state values; and
  `automationLane.targets` groups, values and lanes.
- `tests/pluginparameters_tests.cpp`: a plugin's gestures write touch automation at their samples, its reported
  parameters use its own value and text conversion with the generic fallback, its `module` groups them in
  `parameter.list`, quick controls and `automationLane.targets` (else the plugin's slot name), its `unit` reaches
  `parameter.list` and quick controls in process and through a plugin host process (including an Info rescan that
  changes it), and the same texts reach the engine through a plugin host process; a failed slot's parameters use the
  generic texts without asking its plugin, and a hung host stalls `parameter.list`, `automationLane.targets` and
  `quickControl.list` for at most one query deadline each, with generic texts; `quickControl.loadDefaults` taking a
  hosted plug-in's first automatable, non-hidden, writable parameters in its reported order, skipping read-only, hidden
  and non-automatable ones, in one undo step; and a plugin's `rescanParams` updating its names, texts and values
  transiently in the document, taking the plugin's value for a parameter set with `parameter.set` without sending values
  back, adding a parameter while inactive, in process and through a host process, and a hosted instrument's values
  rescan taking the plugin's fresh values, a rescan the replaced plugin instance reported after undo being skipped, a
  rescan a preset load asked for arriving before its finish command not entering the undo step's previous state, and
  overlapping preset loads or a failed A/B switch releasing their hold so a later rescan reaches the document. It also
  covers the gestures a plugin leaves open: ended when its slot is switched off, when it fails or its host process is
  gone, after a full queue or a late block, at a second begin and before another parameter list replaces the old one; the
  values a plugin sets in late blocks, which all arrive in their order unless a newer value was set before the late
  answer was read, and of which a reload keeps those the new instance has too; and a slot that is off getting the values
  set and reporting its plugin's own changes. Undo and redo of `parameter.set` are checked in the document and in the
  running plugin, for an effect, also while its slot is off, and an instrument: after a value of the plugin's own, a
  value it turned itself, and with another parameter that it turned meanwhile; and for the plugin of a linked or Q-Link
  channel, which the value is passed on to.
