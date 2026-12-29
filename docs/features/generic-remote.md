# Generic remote

Any MIDI controller can drive the mixer's parameters and the engine's commands through the generic remote (#194,
reference manual pp. 1078-1095, 1091-1095 for the generic remote page). The setup is global, like the quick controls'
remote control ([quick-controls.md](quick-controls.md)): it is saved in the settings folder (`generic-remote.json`),
not in the project. The code is `src/engine/midi/genericremote.cpp`.

- **Setup.** `genericRemote.setup` returns it and `genericRemote.set` changes the members it is given (`input`,
  `output`, `smartSwitchDelay`, `autoSelect`, `controls`, `banks`, `bank`), emits `genericRemote.changed` and returns
  it. A setup saved before a member or flag existed loads with it off. `input` is the MIDI input port the remote
  listens on (a key `backend/in/id`, empty for none): the port is opened also when it is hidden from All MIDI Inputs,
  as the reference asks for its remote input (p. 1078). `learn` (the control waiting for a message) and `track` (the
  focused track) are session state.
- **Controls** (the upper table, p. 1092). Each has a `name`, a `status` (`cc`, `noteOn`, `noteOff`, `polyPressure`,
  `programChange`, `programChangeTrigger`, `channelPressure`, `pitchBend`, `nrpn` or `rpn`), a MIDI `channel` (0 to 15),
  an `address` (the controller, note, program or parameter number; `programChange`, `channelPressure` and `pitchBend`
  have none), a `maxValue` (what the control sends at its top, 127 or, for 14-bit statuses, up to 16383) and the flags
  `receive`, `transmit`, `relative` and `pickup`.
- **Banks** (the lower table, pp. 1093-1094). A bank has a name and one assignment, or null, for each control, so a
  device with 16 faders can control 32 channels with two banks; `bank` is the one in use. An assignment has a `target`
  and the flags `pushButton`, `toggle` and `notAutomated`. The target is `{type: "parameter", channel, target}`, a
  parameter of a mixer channel as `parameter.list` names it, `{type: "quickControl", slot}`, a global quick control of
  the instrument with the remote-control focus ([quick-controls.md](quick-controls.md)), `{type: "command", command,
  parameters}`, any engine command, or `{type: "uiCommand", command, parameters}`, a command of the user interface: the
  reference's Command, Transport, Metronome and Control Room devices all come down to commands. The engine announces a
  UI command as `genericRemote.uiCommand`, and the app runs it in the main window as its key would
  (`app::AppUi::followGenericRemote`). Because the setup is global and ids belong to a project, `channel` is the
  channel's position among the mixer's channels (from 0: the tracks that have a channel, in the track list's order, as
  the 16 faders of a bank map onto channels, p. 1094), looked up when a message comes in, so the same setup drives the
  channels of whichever project is open; a position past the last channel does nothing. `channel` null is the focused
  track (the reference's Selected; the app sends the track selected in the project window with `genericRemote.focus`).
  A parameter target with `bus` (`input` or `output`) is the volume of a bus: `channel` is its position among the
  top-level busses of that direction, as the mixer shows them, and `{type: "volume"}` the only target (#3084). A
  command that switches banks, `genericRemote.set` with `bank`, is the reference's bank pop-up menu on a button.
  `genericRemote.set` with controls but no banks cuts or pads the banks' assignments to the new number of controls;
  every bank always has exactly one assignment, or null, for each control.
- **Messages to values.** A message acts on the controls whose status, channel and address match and that have
  `receive`. A note-on with velocity 0 is a note-off and the other way round, so a `noteOn` control also sees the
  release as value 0 and a `noteOff` control sees the release velocity; a program change is a `programChange` message
  (its number is the value) and a trigger of its own program (`programChangeTrigger`, value at the maximum), which lets
  the programs of one controller trigger different assignments (p. 1095). A pitch bend is 14 bits, and the data entry
  after an RPN or NRPN selection (controllers 101/100 and 99/98, then 6 and 38) is decoded as `rpn` or `nrpn` with the
  selected parameter number as its address and the 14-bit data as its value; the null RPN deselects. The value over
  `maxValue` is the amount.
- **Busses and MIDI tracks** (#3084). A bus's volume and a MIDI track's volume and pan are no parameters:
  `parameter.list` names what automation lanes and quick controls can have, a bus's volume has no lane, and a MIDI
  track's volume and pan already have those of CC 7 and CC 10. So the remote sets them with `bus.set` (`volume`) and
  `channel.set` (`midiVolume`, `midiPan`; `src/engine/document/midifader.h`), which write no automation. The flags,
  the undo steps and Transmit work as for parameters. A MIDI track without a value counts as volume 127 and pan 64
  (the center), and a 14-bit control's amount is rounded to the controller's 7 bits. The turns of a `relative` control
  that are smaller than a step add up, until something else changes the value, the control reaches another track or
  project, or the setup is set (any `genericRemote.set`, a bank switch included). A turn that doesn't reach another step
  leaves the project unmodified, but keeps the movement's undo step going. `toggle` goes from the center of a pan to
  the right, on audio and MIDI tracks alike.
- **Flags.** Absolute controls set the parameter to the amount of its range. `relative` (an endless encoder) moves it
  by the amount of the turns: bit 6 of the value is the direction and the lower six bits the number of turns, over
  `maxValue`. `pickup` holds an absolute change back until the control reaches the parameter's value from the side it
  started on. `toggle` switches the parameter between its minimum and maximum on each message; `pushButton` ignores
  messages with value 0, so a button's release doesn't act (with both, press and release together make one toggle,
  p. 1093). `relative`, `toggle` and `pickup` start from what the screen and the feedback show: the value that the
  automation plays (`ProjectModel::playedValue`, and `midiFaderPosition` for a MIDI track's volume and pan), or else the
  parameter's own; linked channels move from there too. A command assignment runs its command for each message, or only
  for those with a value other than 0 with `pushButton`. `notAutomated` sets the parameter without writing automation
  (`parameter.set` with `automate` false, p. 1093).
- **Lights sent back** (#3084). A device that sends back what it receives doesn't run a command again when its light
  goes on: for 100 ms after a value other than 0 went to a command's control, one message with that same value is
  ignored for each light sent, by all controls with that status, channel and address. Any other message of that control
  ends the wait, so a second press counts at once after the button's release, and a button that sends no release can be
  pressed again after 100 ms. A press is also lost within 100 ms after a light that comes on from elsewhere (another
  client, a bank switch, a loaded project), and after a slow command's light when the release came before the light. A
  message's time is when the cue thread collects it, so one that arrived just before the light can count as after it. A
  returned 0 is not recognized, as it looks like the release: such a device needs `pushButton`. Nor are an `rpn`'s or
  `nrpn`'s values, which arrive in two parts, or a device that answers later.
- **Feedback** (`transmit` and `output`, pp. 1091-1092). After every command that announced something, each control with
  `transmit` whose assignment in the current bank has a value gets it on the MIDI output port `output` (a key
  `backend/out/id`, empty for none), as the message that the control itself would send: motor faders, LED rings and
  buttons follow changes from anywhere, undo, the bank, the focused track and what the automation plays
  (`ProjectModel::controlPosition`, and `midiFaderPosition` for a MIDI track's volume and pan). Only what changed since the device last got it or sent it goes out, so a control
  that moves gets no echo of its own value; a stepped parameter's rounded value does go back. A channel that isn't there
  shows 0, and a control whose assignment has no value any more, e.g. in another bank, goes to 0. A 14-bit control on a
  MIDI track's volume or pan gets a value only when it stands in another of the 128 steps, so that the rounding doesn't
  pull at a moving fader. Once the ports changed (`midi.changed`) everything is sent again, as the device may have been
  away. When the setup changes (`genericRemote.set`, Import, Learn), a button that no longer transmits, sends another
  message or is gone gets 0 on the output port it was lit on, and so do all buttons when the port changes. A button is a
  control whose assignment in the bank in use was a command or had `toggle` or `pushButton`; faders and knobs get
  nothing then, as a motor fader that moves to the bottom may take the level with it. The controls that stay are sent
  only what differs from what they show; setting the output to none and back sends everything again. The messages leave
  on the command thread.
- **Lights of transport and metronome buttons** (#3084). A control with `transmit` gets `maxValue` while the function of
  its command is on and 0 while it is off: `transport.play` and `transport.toggle` show playback, `transport.toggle`
  with a `setting` that setting, `transport.record` and the setting `record` recording with its count-in and pre-roll,
  and `transport.set` and `metronome.set` with switches or modes whether these are as the command sets them. Other
  commands, also `transport.stop`, have no value to send, nor has a `programChangeTrigger`.
- **Smart switch** (`smartSwitchDelay` in ms, 0 for never, p. 1081). A button that toggles a parameter (`pushButton` and
  `toggle`) switches it back on its release when it was held for at least the delay, so that the function stays on only
  while the button is held.
- **Auto select** (`autoSelect`, p. 1081). A control that changes a channel named by its position gives that channel's
  track the focus, and `genericRemote.autoSelected` tells the app to select it in the project window.
- **Setup files** (Import and Export, p. 1092). `genericRemote.export` writes the controls and banks as XML of GNUbase's
  own, and `genericRemote.import` replaces them with a file's; the ports and options stay, as they belong to the
  machine. The manual doesn't describe the reference's files, so those are not read.
- **Learn** (p. 1095). `genericRemote.learn` with a control index sets that control from the next message that can be
  learned: its status, channel and address, with `maxValue` at the status's usual top. Note-offs, a note-on with value 0,
  a plain program change and the controllers that select an RPN or NRPN are skipped; a program change is learned as
  `programChangeTrigger`, as the reference does. Learning ends with the first message; `genericRemote.learn` without a
  control ends it too.
- **Input.** The audio engine's MIDI ports queue every channel message of the remote's input, tagged with its port, and
  the cue thread (or `audio.render` offline) sends them in batches to `genericRemote.remoteInput` on the command thread,
  as it does the quick controls' control changes. Messages tagged with another port are ignored, so changing the input
  drops what the old port queued. A run of messages changes parameters with one `genericRemote.setParameters`, an edit
  named Remote control that sets each with `parameter.set`, so the changes write automation as other changes of the
  parameter do, p. 1081, but with `held` false, as a MIDI control has no release: a cycle lap or a locate ends their
  write pass without blocking the lane, #2873. The runs of one movement are one undo step, as those of the quick
  controls' remotes are ([quick-controls.md](quick-controls.md), #2936); a command runs as if called, and one that fails
  announces `genericRemote.failed` with the control, command and error while the other messages go on. Nothing runs on
  an audio thread but the queueing, which the real-time rules allow (no allocation, a lock-free queue).
- **Studio Setup** ([studio-setup.md](studio-setup.md)) has the page Generic Remote (`resources/ui/generic-remote.lua`):
  the ports and options, the table of controls and the current bank's table of assignments, each with the selected
  control's fields below it, Add, Delete, Learn, Import and Export, and the bank list with Rename, Add Bank and Delete
  Bank. The Device list has Command (every command a key can run, by area), Mixer (Selected, a channel by its
  position, with the current project's channel names and parameters, or an output or input bus by its position, with
  its volume) and Global Quick Controls. The page edits a copy of
  the setup that Apply and OK send whole; Learn, Import and Export send it first, since the engine learns into its own
  setup and exports that. While the engine doesn't have the copy, because a number is wrong or the engine refused it,
  the page keeps it, so that it can be corrected.
- **Controller surfaces** ([controller-surfaces.md](controller-surfaces.md)) are the other way to use a MIDI controller:
  a Lua script describes the device, and its controls have mapping pages. They follow the focused track of
  `genericRemote.focus` too.
- **Not yet:** the Mackie Control and HUI protocols (the Mackie Control's devices, channel set, faders, V-pots, channel
  and transport buttons are in [mackie-control.md](mackie-control.md)). Transmit shows nothing for Control Room
  functions. The Remote Control Editor is in [remote-control-editor.md](remote-control-editor.md).
- **Tests:** `tests/genericremote_tests.cpp` covers saving and checking the setup, one saved before the output, every
  status, the flags, banks and commands, learning, RPN and NRPN, the MIDI input through the dummy backend, the feedback
  on a dummy MIDI output (busses, MIDI tracks, transport and metronome buttons, changes, undo, the focused track,
  automation, a device unplugged and back, one that sends its lights' values back, controls that go), small turns of a
  relative control and turns that change nothing, the smart switch, auto select, Not Automated, global quick controls,
  UI commands and setup files. `tests/studiosetup_tests.cpp` drives the page: controls, assignments and banks, Apply
  and Cancel, a wrong number, Learn, Import and Export; and the app running a UI command and selecting the track of the
  control that moved.
