# Quick controls

Track quick controls (#195, reference manual pp. 1007–1013, 1088–1090): eight slots on a track, each assigned an
automatable parameter of the track's channel, for quick access in the inspector and the mixer, and for remote control.
Assignments are saved with the project.

- **Slots.** A track with a channel — audio, MIDI, instrument, group, effect and VCA tracks — has 8 quick control
  slots (`g_maxQuickControls`), each holding the automation target of the assigned parameter or nothing
  (`Track::quickControls`). Tracks without a channel (folders without a group channel, marker, ruler and the other
  special tracks) have none.
- **Commands.** `quickControl.list` returns a track's slots: each with its index (`slot`, 0 to 7) and `target` (the
  target as `parameter.list` names it, or null), and an assigned one also with the parameter's name, range, default,
  unit, whether it is stepped, its options, its current value and display text, and `channel`, the id of the channel
  that the parameter is on. `quickControl.assign` assigns a target to a slot — it must be one of the track's channel's
  parameters, as `parameter.list` lists them — or null to remove the assignment (No Parameter, p. 1010); one undo step,
  emits `track.changed`. `quickControl.set` sets the assigned slot's value from `value` or `text` by running
  `parameter.set` for the parameter's channel, so it goes on to linked channels, touches the parameter and writes
  automation as that does, and `released`, with or without a value, lets go of the control (#2875, pp. 871, 894); one
  undo step, and refused while the slot is empty. `quickControl.clear` removes all assignments (Remove All QC
  Assignments, p. 1010); one undo step.
- **Default quick controls** (pp. 1007-1008, 1010). A track that plays a built-in instrument from the start — an
  instrument track or rack return added with its instrument (`track.add` `instrument`, `sampler.create`, `drum.create`,
  `instrument.createRack`), or a MIDI track added with such a channel as its output — gets the instrument's default
  quick controls in the same undo step (`processors::defaultQuickControls`): the sampler's sound parameters (Coarse,
  Fine, Cutoff, Resonance, Attack, Decay, Sustain, Release), the drum machine's global ones (Level, the delay's time,
  feedback and level, the reverb's room size, time, damping and level), and any other instrument's first 8, such as the
  test synth's Level, Attack and Release; the other slots stay empty. A MIDI track's are the instrument track's
  parameters, with that track in the targets, as its own channel has no instrument parameters. The manual doesn't say
  which of its own instruments' parameters these are, so these are GNUbase's choice. A MIDI track routed to an
  instrument by hand (`channel.set` `output`) gets none (p. 1010). An instrument loaded later (`channel.set`
  `instrument`) assigns nothing either: p. 1007 doesn't tie the defaults to creation, but the ticket limits them to new
  tracks, so this is GNUbase's choice. `quickControl.loadDefaults` (Get Default QCs from Plug-in, p. 1010) then replaces
  all 8 slots with the defaults of the instrument the track plays, one undo step. The instrument decides first: a
  built-in one gives its defaults, a hosted one its global quick controls (below): its first device remote controls
  page's parameters or, without one, its first 8 automatable, non-hidden, writable parameters in the order it reported
  them. A new track that plays a hosted instrument gets those once the audio engine's plugin reports its parameters
  (`plugin.parameters`), without an undo step of their own; an assignment the user makes to the track cancels them. A
  track that plays no instrument gets, instead, the defaults of its channel's first hosted (non-built-in) effect insert
  that has parameters: that plug-in's first 8 automatable, non-hidden, writable parameters in the order it reported them
  (`plugin.parameters`), each a `plugin` target of the insert's slot, the slots past them empty; later inserts add
  nothing. Defaults for effect inserts are GNUbase's own choice; only instrument and MIDI tracks have defaults from
  their plug-in. A track with neither is refused. Inserting the plug-in keeps the track's existing assignments, and such
  assignments are saved with the project like any other.
- **Other tracks' parameters** (p. 1012). With `track` in its target, `quickControl.assign` assigns a parameter of that
  track's channel instead (`Track::quickControlTracks` keeps the track, 0 for the track's own), which the slot lists
  with its target and `quickControl.set` changes. A target with the track's own id is its own channel's. Quick control
  presets and track presets leave such a slot empty, as the reference can't save them as presets either. With that
  track gone, the slot keeps its target but lists no parameter, and `quickControl.set` refuses it.
- **Files.** The assignments are in the track of `project.get`, and in the project file's GNUbase entry
  (`gnubase.json`), as an array of 8 targets or nulls. Files from before them have none; an entry whose type this
  build doesn't know, e.g. from a newer one, leaves its slot empty. A target that no longer fits the channel, e.g. a
  plugin parameter whose plugin was removed, lists with its target but no value, and `quickControl.set` refuses it.
  Duplicating a track (`track.duplicate`) gives the copied plugins new slot ids and remaps the quick controls' plugin
  targets to them, as it does the automation lanes'. In the file another track's parameter has that track's id as
  `track` in its target.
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
  `quickControl.renamePreset` renames one (p. 244), refusing a name another preset has, and
  `quickControl.removePreset` removes one. `quickControl.presetsChanged` announces the presets' names.
- **Track presets** (p. 243, [track-presets.md](track-presets.md)) carry the assignments: `track.savePreset` keeps them,
  a plugin target on the preset's copy of its insert, and `track.loadPreset` gives the track the preset's, a plugin
  target on the track's copy of that insert, in the same undo step as the sound; `track.addFromPreset` and
  `track.import` bring them with the tracks, a plugin target on the copied insert and left empty when the insert stays
  behind.
- **Inspector.** The Quick Controls section (`[section=quickControls]`, pp. 1007–1010) shows a row per slot: a drop-down
  list of the track's parameters (No Parameter first) for the assignment — the list has a width of its own, so that its
  selected text shows on one line — and the value, a drop-down list of the options for a stepped parameter or a value
  field for the others. A drag, wheel turns or a held arrow key on the value are one undo step. A right click on the
  section header opens its context menu: the Presets submenu (pp. 1011, 244) lists the user's presets, of which a click
  loads one onto the track (`quickControl.loadPreset`), then Save Preset..., which asks for a name
  (`quick-control-preset.rml`) and saves the track's assignments under it (`quickControl.savePreset`), and Rename and
  Remove, each with a submenu of the presets, Rename asking for the new name with the old one filled in
  (`quickControl.renamePreset`, `quickControl.removePreset`); the submenu follows `quickControl.presetsChanged`. Then
  Remove All QC Assignments. A Ctrl+click (Cmd+click on macOS) on a slot's list opens the selector of all automatable
  parameters instead (p. 1012): No Parameter, the track's channel's parameters, and the Mixer folder with a submenu of
  every other track with a channel, filled with its parameters from `parameter.list`; a click assigns one to the slot,
  another track's with that track in its target. Such a slot's list shows the track's name before the parameter's. The
  section is unavailable on tracks without a channel. The slots and the parameter list are read with `quickControl.list`
  and `parameter.list` whenever the track shown or the project read changes, so another client's changes show.
- **Mixer** (p. 495). Each strip of a track's channel has the Quick Controls section (`[section=quickControls]`, label
  Quick Controls), hidden by default and shown with Set up Window Layout above the fader section; busses have none, and
  the channel settings window doesn't show it, as the reference has the section in the mixer only. It shows the track's
  8 slots as the inspector does: a drop-down list of the track's channel's parameters (No Parameter first), and below it
  the assigned parameter's value, a drop-down list of the options for a stepped parameter or a value field for the
  others; a slot with another track's parameter shows that track's name before the parameter's. A choice in a list sends
  `quickControl.assign` and a gesture on the value sends the `parameter.set` of the slot's channel and target
  (`ui::quickControlStep`), so that the binding lets go of it as of every other control, one undo step per gesture, and
  the strips read `quickControl.list` and their channel's `parameter.list` while the section is shown — after a project
  read, when a step changes the slots, and when the value of an assigned parameter changes — so another client's
  assignments and values show. Here, in the inspector and in the instrument rack, a slot whose parameter's lane reads
  shows the value that plays at the cursor, also of another track's parameter, and a drag starts from it
  (`EngineBinding::playingSlot`, #2985). The section's header (`.mixer-quick-controls-header`) opens its context menu
  (`#mixer-quickcontrols-menu`, pp. 495–496, 1012–1013), `Show Quick Controls as`: Combined Destination & Value puts
  each slot's destination list and value on one row, and Separate Destination & Value stacks them, which is the default.
  The choice applies to the mixer's strips and is view state without an undo step, local to that mixer. The manual
  doesn't say which view is the default or whether the choice is saved; GNUbase keeps Separate Destination & Value and
  the choice per mixer window. The menu also has Show Automated QC Assignments (pp. 1012-1013), which opens the
  automation tracks of the strip's track's assigned parameters as the inspector's does. Remove All QC Assignments stays
  in the inspector (p. 1010).
- **Read and Write** (p. 1007). R and W above the slots (`[control=quickControls-read]`,
  `[control=quickControls-write]`) switch the automation of the assigned parameters, another track's on that track's
  lane: R makes their lanes read or stop reading, W write or stop writing, each click one undo step
  (`history.transaction` of `automationLane.set`). W adds the lane a parameter lacks, writing (`automationLane.add`),
  since only a lane can take the points a write pass records. R is lit while the assigned parameters have lanes and all
  of them read, W while every assigned parameter's lane writes.
- **Show Automated QC Assignments** (pp. 1012-1013), on the section header's context menu in the inspector and in a
  mixer strip, opens the automation tracks of the assigned parameters whose lanes have points, and of volume whether or
  not it has a lane ("it is always shown as automated", unadded without one), below those already shown
  (`EventDisplay::showAutomationTargets`). It is view state and no undo step.
- **Effect parameters** (p. 1009). A right click on a parameter in an insert slot's control panel in the inspector opens
  the slot's context menu with Add "x" to Quick Controls, which assigns the parameter to the first empty slot (nothing
  while all 8 are taken), and Add "x" to Quick Controls Slot, whose submenu has the 8 slots, x being the parameter's
  name; both send `quickControl.assign` with the plugin target as `parameter.list` names it. Elsewhere on the slot the
  two items are disabled. A MIDI insert's or send's control panel has the same two items on a parameter's right click,
  with its MIDI effect target (`number` the MIDI slot, the sends after the 4 inserts); Select Effect and Remove Insert
  are disabled there, as they act on the inserts.
- **Instrument panel parameters** (p. 1009). A right click on a parameter in a built-in or hosted instrument's generic
  panel opens `#instrument-parameter-menu` with Add "x" to Quick Controls and Add "x" to Quick Controls Slot, where x is
  the parameter's name. Add uses the first empty slot when there is one, and the submenu lets the user choose any of the
  eight slots. Both send `quickControl.assign` with the instrument target as `parameter.list` names it. Right-clicking
  elsewhere in the panel opens its Functions menu.
- **Get Default QCs from Plug-in** (p. 1010), on the section header's context menu, sends `quickControl.loadDefaults`;
  it is disabled unless the track plays an instrument, its own or as a MIDI track the one of the channel it plays into.
- **QC Learn Mode** (p. 1009). With Learn above the slots on (`[control=quickControls-learn]`), a click on a slot's
  list selects that slot (its row gets `.selected`, which the themes style) instead of opening the list, and the next
  parameter moved — set through `parameter.set` or `channel.set`, from any view or client — goes into it with
  `quickControl.assign`, another track's with that track in its target. Each `automation.touched` event is a touch, and
  its most recent parameter is the one moved: also the one moved last before Learn was turned on, and the one just
  learned, into another slot. A parameter that the slot has, or that just went into it, isn't assigned again, so a drag
  assigns once. The slot stays selected until another is clicked, Learn is turned off or another track shows. It is a
  mode of the inspector, not of the engine: a client does the same with `automation.touched` and `quickControl.assign`.

- **Remote control** (pp. 1088–1090). The track quick controls have a MIDI remote control whose setup is saved globally
  in the settings folder (`quick-control-remote.json`, user setting `quickControl.remote`), not with the project:
  `quickControl.remote` reads it and `quickControl.setRemote` changes `input` (the MIDI input port key, `backend/in/id`,
  or empty for none), `output` (the MIDI output port key, `backend/out/id`, or empty for none), `pickup` (pick-up mode)
  and `controls` (8 slots, each null or the control change's `channel`, 0 to 15, and `controller`, 0 to 127), keeps what
  the call leaves out and emits `quickControl.remoteChanged`. The chosen input opens even when hidden, and its control
  changes still pass to the tracks. `quickControl.learnRemote` makes a slot (`slot`, 0 to 7) the one that the next
  control change on the remote input assigns there, or stops learning with no slot or null; a control assigned to
  another slot moves to this one, and learning stays on the slot until stopped. `quickControl.remoteInput` takes the
  events the audio engine reads from the remote input (each `channel`, `controller` and `value`, plus the `port` it came
  from as the audio engine tags it) and is the only path that changes parameters: events tagged with a port other than
  the current input are ignored, so changing the input drops what was still queued from the old one; while a slot
  learns, the first event binds it; otherwise each control change on a bound channel and controller sets the focused
  track's slot to the control's value over its assigned parameter's range (a stepped parameter rounds as `parameter.set`
  does), with link groups passed on and automation written as `quickControl.set` does (p. 1081), but with `held` false,
  as a MIDI control has no release. One movement is one undo step, also of several controls at once and of the track,
  global and generic remotes together (#2936): the audio engine hands the messages over every 5 ms, and a call joins the
  last call's step (`ProjectModel::remoteMovement`) unless its `time` is more than 500 ms later or another edit came in
  between. With `pickup` on, a slot whose parameter changed elsewhere keeps the parameter until the control reaches the
  value that the slot shows, which is the one that the automation plays or else the parameter's own (#3212), then
  follows it. With an `output`, each bound control gets its slot's value back as the control change
  it sends itself, 0 for an empty slot, whenever the value it shows changed, by any client, undo, another focused track
  or automation, but not when the control sent it (`sendQuickControlFeedback`, as the generic remote's feedback,
  [generic-remote.md](generic-remote.md)). The focused track is the track selected in the project window (`app::AppUi`
  sends `quickControl.remoteFocus`); other clients set it or none (null) with `quickControl.remoteFocus`, and it is
  session state, not saved. The global (VST) quick controls have a setup of their own beside it in the same file
  (`quickControl.globalRemote`): `quickControl.globalRemote`, `quickControl.setGlobalRemote`,
  `quickControl.globalRemoteFocus`, `quickControl.learnGlobalRemote` and `quickControl.globalRemoteInput` work as the
  track ones do, with `quickControl.globalRemoteChanged`, and drive the global slots of the focused instrument track or
  rack return (the focus the rack keeps in the engine with `quickControl.globalRemoteFocus`; a track that plays no
  instrument is refused). In Studio Setup, the Track Quick Controls page (p. 1088) has the MIDI Input and MIDI Output
  lists, Pick-up Mode, Learn and the 8 slots' Control Name, MIDI Status, Channel and Address; choosing a slot with Learn
  on sends `quickControl.learnRemote`, a learned control shows in its row, Apply and OK send the MIDI Input, MIDI Output
  and Pick-up Mode with `quickControl.setRemote`, and closing the dialog stops learning. The Global Quick Controls page
  (p. 1090) does the same for the global quick controls with the `globalRemote` commands.
- **Global (VST) quick controls** (pp. 243–244, 985–986, 1089–1090). A track that plays an instrument — an instrument
  track or a rack return — has the instrument's global quick controls: up to 8 (`g_maxQuickControls`) of the
  instrument's own parameters, which the rack shows for each loaded instrument ("up to 8 quick controls for each added
  instrument"). They are not a track's own quick controls above, and the user doesn't assign them: the instrument
  provides them. A built-in instrument keeps the defaults `processors::defaultQuickControls` gives it — the same a new
  track's quick controls default to (p. 243) — and a plugin instrument provides its own: its first remote controls page
  for the device (not for a preset) that names automatable parameters, each in its slot, or its first 8 automatable,
  non-hidden, writable parameters in the order it reported them when it has no such page; which page to use is GNUbase's
  choice, as the manual doesn't say. `quickControl.globalList` returns them as `quickControl.list` returns a track's,
  each slot's target an `instrument` target of the track's channel; values change through `parameter.set` with that
  target, the only write path. A MIDI track that plays another track's instrument has none: they belong to the
  instrument that plays. They aren't saved with the project, since they come from the instrument, and nothing about them
  is undoable. In the rack (pp. 985–986, 1089–1090), each loaded instrument has a focus button
  (`.instrument-global-focus`), a Show/Hide global quick controls button (`.instrument-global-toggle`) and up to 8 rows
  (`.instrument-global-controls`) with the parameter's name, or No Parameter for an empty slot, and a value field or
  options list. A value gesture sends `parameter.set` with the slot's target in one undo step. The toolbar has Show
  All/Hide All global quick controls (`#instrument-global-all`), Previous and Next focus buttons
  (`#instrument-focus-prev`, `#instrument-focus-next`) wrapping among loaded instruments, and Settings
  (`#instrument-global-settings`, menu `#instrument-global-settings-menu`) with Show global quick controls for One Slot
  Only (`#instrument-global-one`) and Remote-Control Focus for global quick controls follows track selection
  (`#instrument-focus-follow`). The focus follows a selected instrument track or rack return, or the instrument a
  selected MIDI track plays into. The focus is also the engine's remote-control focus for the global (VST) quick
  controls (`quickControl.globalRemoteFocus`); the modes and expansions are local to each rack window, and none of them
  adds an undo step. Unloaded returns have no global quick controls. The slots follow the instrument a track plays, and
  channel-only steps refresh their values without a project read.

## Not yet

Factory quick control presets and resetting them to the default assignments (pp. 243–244), which the maintainers left
out until someone specifies them, as the manual doesn't say what they contain; Add "x" to Quick Controls (p. 1009) in
the generic control panel of a hosted instrument, which doesn't exist yet (#73), while a hosted effect's control panel
has it and a plugin's own editor offers it in Kuhbeat's parameter menu
([plugin-hosting.md](plugin-hosting.md#plugin-host-menus)); MIDI Channel follows track selection in the rack (p. 986),
which has no MIDI channel selector yet; saving the mixer quick controls view choice and the rack's global quick control
modes and focus across sessions, which the manual doesn't specify; the other remote devices (#194). Controls that send
something other than controllers (pitch bend, pressure, relative encoders) go through the generic remote
([generic-remote.md](generic-remote.md)), whose assignments reach the global quick controls.

## Checks

- `tests/hostmenu_tests.cpp`: Add "Gain" to Quick Controls and to quick control 3 from Kuhbeat's parameter menu in
  every hosting mode, as the plugin's HostContextMenu asks for them, and the menu entries themselves with their actions.
- `tests/quickcontrols_tests.cpp`: `quickControl.list`'s 8 empty slots, tracks without a channel refused, and the
  assignments in `project.get`; `quickControl.assign` of fader, strip, mute and instrument parameters, the refusals
  (slot out of range, unknown target, a target the channel lacks, a key that doesn't belong to the target's type), a
  replaced and a cleared slot, undo and redo, and the `track.changed` event to every client; `quickControl.set` by value
  and text, stopped at the range, stepped parameters rounded and set by an option's name, the channel's value changed,
  one undo step, and the refusals (empty slot, slot out of range, value and text at once, text that isn't a value);
  `quickControl.clear` in one undo step; the assignments saved with the project, in `projectFromJson` and
  `project.save`/`project.load`, files from before them and with an unknown target type; and duplicating a track
  remapping a plugin parameter's quick control to the copied slot, which `quickControl.set` then changes on the copy
  only; the presets saved from one track (no undo step, `quickControl.presetsChanged` with the names), with a plugin
  target by insert position and plugin and one whose plugin is gone as an empty slot, loaded onto another audio track
  (with one insert, with two, and with another plugin at that insert) and a MIDI track in one undo step, removed, the
  refusals (unknown preset, empty name, unknown track), and kept in the settings folder for the next start, with a
  preset this build can't read skipped; an instrument and a MIDI effect target saved with the test synth and the
  arpeggiator, loaded onto a track with those and left empty on one with the sampler and a transformer, and a file's
  target that doesn't name its instrument skipped; `quickControl.renamePreset` keeping the preset's place and
  assignments, announced and kept for the next start, and refusing an unknown preset, a name another has and an empty
  one; track presets carrying the assignments into `track.loadPreset` (one undo step, a plugin target on the track's
  copy of its insert) and `track.addFromPreset`; and another track's volume assigned, set through the slot, saved with
  the project, left out of both kinds of presets, and listed without a parameter once that track is gone, with the
  refusals (unknown track, a track without a channel, a parameter its channel lacks). The default quick controls: a new
  instrument track with the test synth, a MIDI track added playing it (on the synth's track), a sampler and a drum track
  getting theirs, and none for an audio, a MIDI and an instrument track added without an instrument;
  `quickControl.loadDefaults` replacing the slots in one undo step, announced to every client, for an instrument track
  and a MIDI track routed to it later, and refusing an audio track and an unknown one; and a hosted effect insert's
  plug-in defaults: the plug-in's first 8 automatable, non-hidden, writable parameters in its reported order (the test
  gain's one parameter with the other slots empty, the parameter stress plug-in's first 8 in order), only the first
  insert with parameters supplying them, existing assignments kept until `loadDefaults` replaces them in one undo step,
  the assignments saved and reloaded with the project, and a track with a hosted instrument and a hosted effect insert
  taking the instrument's remote controls page; and a hosted instrument's global quick controls from its remote controls
  page's slots (gaps kept) or, without the extension, its first 8 automatable parameters in reported order, a value
  changed through `parameter.set`, a MIDI track routed to it getting them through `loadDefaults` with that track in the
  targets, and a new instrument track, rack return and its MIDI track getting them once the plugin reports its
  parameters while an instrument loaded later gets none. The global (VST) quick controls: `quickControl.globalList`'s 8
  slots of a test synth track, a new instrument track's, a sampler's, a rack return's, and the defaults a track gets
  after `channel.set` loads another instrument; a hosted instrument's remote controls page and its parameter fallback; a
  value changed through `parameter.set`, shown in the slot and taken back by undo; the refusals (a MIDI track that plays
  the instrument, an audio track, an unknown track); the user's assign, set, clear and load-default commands gone; and
  no `globalQuickControls` in `project.get`, the file or a project made from it, with the slots back after
  `project.save` and `project.load`. The remote control: `quickControl.remote`'s defaults, `quickControl.setRemote`
  saving the input, pick-up mode and controls globally and refusing out-of-range controls or a wrong slot count,
  `quickControl.remoteFocus` keeping a track or none and refusing an unknown one, `quickControl.learnRemote` binding the
  next control change, moving it from another slot, keeping learn until stopped, and the `quickControl.remoteChanged`
  event, with the setup back after an engine restart; on the dummy MIDI input, a bound controller changes the focused
  track's slot only, messages from other controllers, channels or input ports do nothing, a movement is one undo step
  that undo takes back and a pause or another edit starts a new one, for both remotes, the focus changes the slot's
  track, and pick-up mode waits until the control reaches a parameter's value, both at first and after the parameter
  changed elsewhere; events tagged with another input port ignored by `quickControl.remoteInput`, and changing the input
  while the device runs dropping queued events from the old port without losing the new port's. The global (VST) quick
  controls' remote control: `quickControl.globalRemote`'s defaults, `setGlobalRemote`'s saved setup and refusals,
  `globalRemoteFocus` keeping an instrument track or rack return and refusing an audio track or an unknown one,
  `learnGlobalRemote` and `quickControl.globalRemoteChanged`, with the setup kept beside the track one and back after an
  engine restart; on the dummy MIDI input, the focused instrument's global slot changing while the other instrument's
  stays, the other controller, channel and input port doing nothing, undo steps, focus changes, and pick-up mode before
  and after a parameter changed elsewhere. The MIDI output of both remotes: every bound control's value at first, then
  only what changes, by a command, undo or another focused track, and none of what the control sent itself.
- `tests/quickcontrols_ui_tests.cpp`: the inspector's section assigns Volume and Mute to slots from the drop-down
  lists, the value field and the options list change the parameters (one undo step, undo takes it back), No Parameter
  and Remove All QC Assignments from the section header's context menu clear the slots, its Presets submenu saves a
  track's assignments under the name given, loads them onto another track in one undo step, renames the preset with
  the old name filled in and removes it, a Ctrl+click on a slot assigns another track's parameter from the Mixer
  folder, which the slot shows with that track's name, and No Parameter there clears it, the section is unavailable on
  a marker track, assignments and values from another client show, and every assignment list's box is at least as
  wide as its selected text needs on one line; R making the assigned parameters' lanes read and W making them write,
  adding the lane a parameter lacks, each in one undo step, and both switched off again with the buttons lit to match;
  Show Automated QC Assignments opening a lane with points and volume unadded but not a lane without points; and QC
  Learn Mode assigning the next parameter moved to the slot clicked, through `parameter.set` and through another
  track's `channel.set` (with that track), and nothing once it is off; and a gain-and-pan insert's Gain added from its
  control panel's context menu to the next empty slot and to the slot chosen, the items disabled off a parameter; and
  Get Default QCs from Plug-in disabled on an audio track and giving an instrument track its defaults back in one undo
  step; an arpeggiator's Gate added from a MIDI insert's and a MIDI send's control panel, with Select Effect and
  Remove Insert disabled there; and the remote control's focused track following the track selected in the project
  window, and none once no track is selected.
- `tests/studiosetup_tests.cpp`: the Track Quick Controls remote page and the Global Quick Controls remote page each pick
  the MIDI input and Pick-up Mode and send them with Apply, learn Control Change on a slot from the keyboard's control
  change and show its status, channel and address, stop learning when the dialog closes, and show their setup again
  when they open, each on its own page without touching the other's setup.
- `tests/mixerwindow_tests.cpp`: a mixer window's Quick Controls section is hidden until Set up Window Layout shows it,
  and only a track's strip has it; its slots assign Volume and Mute from their drop-down lists and change them from the
  value field and the options list (one undo step, undo takes it back), No Parameter clears a slot, another client's
  assignment and value show, and `quickControl.clear` empties every slot. The section header's Show Quick Controls as
  menu starts in Separate Destination & Value with the destination above the value, switches every strip to Combined
  Destination & Value with them on one row and back, checks the chosen item, and adds no undo step; Show Automated QC
  Assignments from a strip's header opens the automation tracks of the assigned parameters with points and of volume
  without a lane, another track's on that track, without an undo step; its header and menu are translated in pseudo
  mode.
- `tests/instrumentrack_ui_tests.cpp`: each loaded instrument's global quick controls expand and collapse from its
  button, show the instrument's 8 slots from `quickControl.globalList`, change a value through `parameter.set` in one
  undo step with no project read, follow an external `parameter.set` and a `channel.set` to another instrument; Show
  All/Hide All global quick controls, the per-instrument and Previous/Next focus, Show global quick controls for One
  Slot Only and the focus following an instrument track, a rack return and a MIDI track routed to one, all without undo
  steps; unloaded returns have disabled controls; the new toolbar, entry and settings menu text, the parameter name span
  marked as user data and the empty-slot fallback are translated in pseudo mode; and an instrument panel's parameter
  context menu adds Level and Attack to the next empty and a chosen quick control slot for an instrument track and a
  rack return, one undo step each, opens the panel's Functions menu elsewhere, assigns nothing when all 8 slots are
  taken, and its menu text is translated in pseudo mode. A hosted track and hosted rack instrument also assign Volume to
  the next empty slot and Release to a chosen slot from their generic editor.
