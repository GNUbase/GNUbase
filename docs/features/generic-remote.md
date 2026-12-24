# Generic remote

Any MIDI controller can drive the mixer's parameters and the engine's commands through the generic remote (#194,
reference manual pp. 1078-1095, 1091-1095 for the generic remote page). The setup is global, like the quick controls'
remote control ([quick-controls.md](quick-controls.md)): it is saved in the settings folder (`generic-remote.json`),
not in the project. The code is `src/engine/midi/genericremote.cpp`.

- **Setup.** `genericRemote.setup` returns it and `genericRemote.set` changes the members it is given (`input`,
  `controls`, `banks`, `bank`), emits `genericRemote.changed` and returns it. `input` is the MIDI input port the remote
  listens on (a key `backend/in/id`, empty for none): the port is opened also when it is hidden from All MIDI Inputs,
  as the reference asks for its remote input (p. 1078). `learn` (the control waiting for a message) and `track` (the
  focused track) are session state.
- **Controls** (the upper table, p. 1092). Each has a `name`, a `status` (`cc`, `noteOn`, `noteOff`, `polyPressure`,
  `programChange`, `programChangeTrigger`, `channelPressure`, `pitchBend`, `nrpn` or `rpn`), a MIDI `channel` (0 to 15),
  an `address` (the controller, note, program or parameter number; `programChange`, `channelPressure` and `pitchBend`
  have none), a `maxValue` (what the control sends at its top, 127 or, for 14-bit statuses, up to 16383) and the flags
  `receive`, `relative` and `pickup`. The flag Transmit and the MIDI output, which send feedback to the device, are not
  there yet.
- **Banks** (the lower table, pp. 1093-1094). A bank has a name and one assignment, or null, for each control, so a
  device with 16 faders can control 32 channels with two banks; `bank` is the one in use. An assignment has a `target`
  and the flags `pushButton` and `toggle`. The target is `{type: "parameter", channel, target}`, a parameter of a
  mixer channel as `parameter.list` names it, or `{type: "command", command, parameters}`, any engine command: the
  reference's Command, Transport, Metronome and Control Room devices all come down to commands. Because the setup is
  global and ids belong to a project, `channel` is the channel's position among the mixer's channels (from 0: the
  tracks that have a channel, in the track list's order, as the 16 faders of a bank map onto channels, p. 1094),
  looked up when a message comes in, so the same setup drives the channels of whichever project is open; a position
  past the last channel does nothing. `channel` null is the focused track (the reference's Selected; the app sends the
  track selected in the project window with `genericRemote.focus`). A command that switches banks, `genericRemote.set`
  with `bank`, is the reference's bank pop-up menu on a button. `genericRemote.set` with controls but no banks cuts or
  pads the banks' assignments to the new number of controls; every bank always has exactly one assignment, or null,
  for each control.
- **Messages to values.** A message acts on the controls whose status, channel and address match and that have
  `receive`. A note-on with velocity 0 is a note-off and the other way round, so a `noteOn` control also sees the
  release as value 0 and a `noteOff` control sees the release velocity; a program change is a `programChange` message
  (its number is the value) and a trigger of its own program (`programChangeTrigger`, value at the maximum), which lets
  the programs of one controller trigger different assignments (p. 1095). A pitch bend is 14 bits, and the data entry
  after an RPN or NRPN selection (controllers 101/100 and 99/98, then 6 and 38) is decoded as `rpn` or `nrpn` with the
  selected parameter number as its address and the 14-bit data as its value; the null RPN deselects. The value over
  `maxValue` is the amount.
- **Flags.** Absolute controls set the parameter to the amount of its range. `relative` (an endless encoder) moves it
  by the amount of the turns: bit 6 of the value is the direction and the lower six bits the number of turns, over
  `maxValue`. `pickup` holds an absolute change back until the control reaches the parameter's value from the side it
  started on. `toggle` switches the parameter between its minimum and maximum on each message; `pushButton` ignores
  messages with value 0, so a button's release doesn't act (with both, press and release together make one toggle,
  p. 1093). A command assignment runs its command for each message, or only for those with a value other than 0 with
  `pushButton`.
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
- **Not yet:** the Studio Setup page for the table (Import and Export of the reference's setup files, the Bank menu and
  the Add and Delete buttons), the Not Automated flag, the Transmit flag and the MIDI output, Smart Switch Delay and
  Enable Auto Select (p. 1081), the Remote Control Editor (pp. 1083-1087), joystick input (p. 1087), and the Mackie
  Control and HUI protocols.
- **Tests:** `tests/genericremote_tests.cpp` covers saving and checking the setup, every status, the flags, banks and
  commands, learning, RPN and NRPN, and the MIDI input through the dummy backend.
