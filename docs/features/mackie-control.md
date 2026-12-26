# Mackie Control

Control surfaces that speak the Mackie Control protocol (#194, Remote Control Devices pp. 5–52, reference manual
pp. 1078–1082) drive the mixer's channels, the transport and the main mix bus. The code is
`src/engine/midi/mackiecontrol.cpp`; the studio setup page is `resources/ui/mackie-control.lua`.

- **Setup.** A device is added on the studio setup page ([studio-setup.md](studio-setup.md)) with a name, a MIDI input
  and output (None, or any port) and Enable Auto Select. `mackieControl.list` returns the devices with their `id`,
  `name`, `input`, `output` and `autoSelect`, and the session state `bank` (the channel set's first channel, as a
  position among the mixer's channels, from 0) and `selected` (the selected channel's position, or null).
  `mackieControl.add`, `.set` and `.remove` change the list (at most 8 devices: a main unit and its extenders, whose
  eight strips follow the ones before them as one continuous surface), `mackieControl.reset` sends a device everything
  it shows again, as after the communication with it was interrupted (reference manual p. 1080). The devices are saved
  globally in the settings folder (`mackie-controls.json`), not in the project; `bank` and `selected` are session state.
  The input ports are opened also when hidden from All MIDI Inputs, as the reference asks for its remote inputs
  (p. 1078). The events are `mackieControl.changed` (the list) and `mackieControl.selected` (the track of the channel
  a SELECT button or a touched fader selected, which the app selects in the project window, as with the generic remote's
  auto select).
- **The channel set.** The strips of all devices together show the mixer's channels (the tracks that have a channel, in
  the track list's order) from `bank` on. The BANK buttons (notes 46 and 47) shift the set by 8 channels, held at the
  last channels, and with SHIFT (note 70) by 1.
- **Input.** The audio engine queues every channel message of the devices' inputs, tagged with its port, and the cue
  thread (or `audio.render` offline) sends the batches to `mackieControl.remoteInput`, which gives each message to the
  device whose input port it came from (a message without a port goes to the first device). All messages are on MIDI
  channel 0:
  - A **fader** is a pitch bend on the strip's channel (0 to 7), 14 bits from 0 to 16383, and sets its channel's volume
    absolutely over the fader's range; the first device's master fader (channel 8) sets the main mix bus's volume. A
    fader's touch (notes 104 to 111) selects its channel when the device has Enable Auto Select (p. 8, 1081).
  - A **V-pot** is a control change 16 to 23: bit 6 of the value is the direction, the lower six bits the number of
    clicks, and each click moves its channel's pan by 1/64 of its range. A V-pot's push (notes 32 to 39) switches its
    channel's listen (p. 12).
  - The **REC, SOLO, MUTE and SELECT** buttons (notes 0 to 7, 8 to 15, 16 to 23, 24 to 31) switch the channel's record
    arm, solo, mute, or select it (pp. 11–12); the buttons act on their press, not their release.
  - The **STOP, PLAY and RECORD** buttons (notes 93, 94, 95) run `transport.stop`, `transport.play` and
    `transport.toggle` with `setting` `record` (p. 46).
  - A run of messages changes the channels in one undo step of `mackieControl.setChannels` (an edit named Remote
    control, one movement one step, as the generic remote's are, #2936), each change a `parameter.set`, `channel.set` or
    `bus.set`, writing automation as the reference does (p. 1081), with `held` false as a MIDI control has no release
    (#2873).
- **Feedback.** After every command that announced something, each device with an output gets what changed since it
  last got it: the motor faders (pitch bends on the strips' channels, and the master on 8 of the first device) follow
  the channels' volumes and what the automation plays (`ProjectModel::controlPosition`), the V-pots' LED rings
  (control changes 48 to 55, mode 3, the pan around the center) follow the pans, and the buttons' LEDs (notes on with
  velocity 127, off with 0) follow the record arm, solo, mute and the selected channel. A control that moved gets no
  echo of its own value. A channel set shift, a setup change, `mackieControl.reset` and a `midi.changed` (the device may
  have been away) send everything again.

## Not yet

- The device displays (the SysEx text rows) and the connection handshake's SysEx messages: the MIDI output carries
  channel messages only, so they come when it carries SysEx. The REWIND and FAST FWD buttons (notes 91 and 92, with
  SHIFT to the project's start and end), the CYCLE, PUNCH, marker and locator buttons, the function buttons F1 to F8
  with their user commands, the V-pot assignment modes (sends, EQ, plug-in parameters, quick controls), the channel
  visibility buttons 1 to 8, the MOTORS button, the transport wheel and the navigation and zoom buttons.
- Mackie HUI (Remote Control Devices pp. 53–63): its protocol differs in the faders' and buttons' messages and its
  displays.
- The Remote Control Editor for plug-in parameter layouts (reference manual pp. 1083–1087), and joystick input for the
  panners (pp. 831, 1087).

## Tests

`tests/mackiecontrol_tests.cpp`: the devices are added, changed, saved globally and removed, with refusals; the
faders, V-pots, buttons, bank and shift, the master fader, the transport buttons and the selected channel's event; two
devices as one surface; the MIDI input through the dummy backend while the engine renders; the faders, rings and LEDs
on a dummy MIDI output (changes from anywhere, undo, the channel set's shift, reset, a removed device); fader touch
with Enable Auto Select; one movement as one undo step. `tests/studiosetup_tests.cpp` drives the page: add, set ports,
name and Enable Auto Select, apply, reset, remove and OK.
