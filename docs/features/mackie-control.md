# Mackie Control

Control surfaces that speak the Mackie Control protocol (#194, Remote Control Devices pp. 5–52, reference manual
pp. 1078–1082) drive the mixer's channels, the transport and the main mix bus. The code is
`src/engine/midi/mackiecontrol.cpp` (the commands and what the devices' messages do) and
`src/engine/midi/mackiesurface.cpp` (what the V-pots are assigned to, and everything the devices show); the studio setup
page is `resources/ui/mackie-control.lua`.

- **Setup.** A device is added on the studio setup page ([studio-setup.md](studio-setup.md)) with a name, a MIDI input
  and output (None, or any port), Enable Auto Select and its user commands. `mackieControl.list` returns the devices with
  their `id`, `name`, `input`, `output`, `autoSelect` and `commands`, and the session state: `bank` (the channel set's
  first channel, as a position among the shown channels, from 0), `selected` (the selected channel's position, or null),
  the V-pots' `mode` with its `page` and `item`, and `flip`.
  `mackieControl.add`, `.set` and `.remove` change the list (at most 8 devices: a main unit and its extenders, whose
  eight strips follow the ones before them as one continuous surface), `mackieControl.reset` sends a device everything
  it shows again, as after the communication with it was interrupted (reference manual p. 1080), and
  `mackieControl.select` selects the channel of a track, as the app calls it when the project window's track selection
  changes, so that the SELECT buttons' LEDs follow it. The devices are saved
  globally in the settings folder (`mackie-controls.json`), not in the project; `bank` and `selected` are session state,
  the latter kept as the channel's id, so that it stays the selected one when tracks are added, moved or removed around
  it. The input ports are opened also when hidden from All MIDI Inputs, as the reference asks for its remote inputs
  (p. 1078). The events are `mackieControl.changed` (the list) and `mackieControl.selected` (the track of the channel
  a SELECT button or a touched fader selected, announced on every press, which the app selects in the project window,
  as with the generic remote's auto select).
- **The channel set.** The strips of all devices together show the mixer's channels (the tracks that have a channel, in
  the track list's order) from `bank` on. The BANK buttons (notes 46 and 47) shift the set by 8 channels, held at the
  last channels, and with SHIFT (note 83) by 1. The set is held when channels go away too: when tracks are removed so
  that the bank would pass the last channels, it stops there. SHIFT with the buttons 1 to 8 of the right FADER BANKS
  section (notes 62 to 69) shows only one type of channel: 1 and 8 all, 2 audio, 3 groups, 4 effect channels, 5
  instruments, 6 MIDI (pp. 10–11).
- **Input.** The audio engine queues every channel message of the devices' inputs, tagged with its port, and the cue
  thread (or `audio.render` offline) sends the batches to `mackieControl.remoteInput`, which gives each message to the
  device whose input port it came from (a message without a port goes to the first device). All messages are on MIDI
  channel 0:
  - A **fader** is a pitch bend on the strip's channel (0 to 7), 14 bits from 0 to 16383, and sets its channel's volume
    absolutely at the fader's position on the mixer's fader scale (0 dB at three quarters,
    `engine/document/volumescale.h`, as the fader on the screen), not linear in dB; the first device's master fader
    (channel 8) sets the main mix bus's volume the same way. A fader's touch (notes 104 to 111) selects its channel
    when the device has Enable Auto Select (p. 8, 1081).
  - A **V-pot** is a control change 16 to 23: bit 6 of the value is the direction, the lower six bits the number of
    clicks. It changes what its mode assigns to it (below): each click is a step of a stepped parameter, else 1/64 of the
    parameter's range, which is the mixer's fader scale for volumes and send levels and logarithmic for frequencies.
    While automation plays the parameter, the first click of a movement starts from the played value, which the ring and
    the display show, as the controls on the screen do; the next ones go on from there, until a pause of 500 ms. A
    fader's movement moves the linked channels from the played value in the same way.
    A V-pot's push (notes 32 to 39) switches its channel's monitoring in the pan mode (p. 12).
  - The **REC, SOLO, MUTE and SELECT** buttons (notes 0 to 7, 8 to 15, 16 to 23, 24 to 31) switch the channel's record
    arm, solo, mute, or select it (pp. 11–12); the buttons act on their press, not their release. SHIFT and PROJECT (77)
    make the SOLO buttons listen buttons and back (p. 13).
  - The **transport section** (pp. 46–48): STOP, PLAY and RECORD (93, 94, 95) run `transport.stop`, `transport.play` and
    `transport.toggle` with `setting` `record`; STOP while the transport stands returns the cursor to where playback
    started. REWIND and FAST FWD (91, 92) move the cursor by a second and, while they are held, wind on as the transport
    bar's buttons do; with SHIFT they go to the project's start and end. LEFT and RIGHT (84, 85) go to the locators, and
    with SHIFT set them to the cursor. CYCLE (86) and PUNCH (87) switch the cycle and Punch In. PREVIOUS, ADD and NEXT
    (88, 89, 90) go to the markers around the cursor or add one there. The **transport wheel** (control change 60) moves
    the cursor by a sixteenth note a click, or by a frame while the time display shows timecode; the manual names no step.
  - The **master section** (pp. 13–14, 49–52): UNDO and REDO (70, 71; SHIFT and UNDO opens the edit history), SAVE (72;
    with SHIFT to a new version), REVERT (73), READ and WRITE (74, 75) for the selected track's automation, with SHIFT for
    all tracks', MIXER (78; with SHIFT it ends every listen), EDIT (51) for the channel settings, SOLO DEFEAT (82; with
    SHIFT it ends every mute), MOTORS (79), and the navigation buttons (96 to 99), which select the previous or
    next track or event in the project window, or zoom it after ZOOM (100). The buttons' numbers and names are those of
    the layout the manual shows (p. 7), which puts SHIFT at the place of the protocol's ENTER button.
  - The **function buttons** F1 to F8 (54 to 61), the same with SHIFT, and the foot switches (102, 103) run the user
    commands assigned to them on the setup page (`commands` of `mackieControl.set`, reference manual p. 1082): any command
    that a key command can run, as `{type: "command"}` for one of the engine's and `{type: "uiCommand"}` for one of the
    user interface's.
  - What belongs to the user interface (SAVE, MIXER, the navigation buttons, user commands of type `uiCommand`) is
    announced as `mackieControl.uiCommand` with `command` and `parameters`, and the app runs it as the key command does.
    A command that is refused, such as a STOP while the recording is locked, is logged and loses none of the messages
    around it.
  - A run of messages changes the channels in one undo step of `mackieControl.setChannels` (an edit named Remote
    control, one movement one step, as the generic remote's are, #2936), each change a `parameter.set`, `channel.set` or
    `bus.set`, writing automation as the reference does (p. 1081), with `held` false (#2873). A change the channel
    doesn't have — record arm on a group or effect channel, listen on a MIDI channel — is skipped, so that the rest of
    the batch still applies.
- **The V-pots' modes** (pp. 15–45). The ASSIGNMENT section's buttons and those of the master section choose the mode,
  whose button is lit, or blinks for the one with SHIFT. The CHANNEL buttons (48, 49) turn its pages, with SHIFT to the
  first and the last. The modes that belong to the selected channel or to one plugin use the V-pots of all devices, from
  left to right.

  | Button (note) | Mode | Pages |
  | --- | --- | --- |
  | PAN (42) | `pan` | left-right; front-rear of channels with a surround panner |
  | FIRST (40) | `routing` | monitoring, input gain, input phase |
  | LAST (41) | `sends`: the selected channel's | levels, on, pre-fader, then the same of the next sends |
  | SHIFT + LAST | `channelSends`: one send of each channel, the next one with each press | level, on, pre-fader |
  | EQ (44) | `eq` | the bands' frequency and gain; a push switches a V-pot to the band's quality or switch |
  | SHIFT + EQ | `eqPages` | the same on two pages |
  | DYN/FX/AUX (45) | `strip` | V-pot 1 selects the gate, compressor or limiter, V-pot 2 switches it; then its parameters |
  | PLUG-INS (43) | `inserts` | V-pot 1 selects the insert slot, V-pot 2 switches the plugin; then its parameters |
  | SENDS (76) | `effectInserts` | the same for the first insert of the effect channel that V-pot 1 selects |
  | MASTER (81) | `masterInserts` | the same for the main mix bus's inserts |
  | INSTRUMENT (80) | `instrument` | the selected channel's instrument; then its parameters |
  | SHIFT + INSTRUMENT | `instruments` | V-pot 1 selects one of all instruments; then its parameters |
  | SHIFT + PLUG-INS or MASTER | `quickControls` | the selected track's quick controls |

  FLIP (50) switches the faders' and the V-pots' functions: the faders then set the mode's parameters, the V-pots the
  volumes.
- **Feedback.** After every command that announced something, each device with an output gets what changed since it last
  got it (and nothing runs when no device has an output):
  - The **motor faders** (pitch bends on the strips' channels, and the master on 8 of the first device) follow the
    channels' volumes and what the automation plays (`ProjectModel::controlledParameters`), on the mixer's fader scale.
    They are a closed servo loop (the protocol's MIDI implementation): the host sends each fader message back, or the
    fader returns to its old place, so a fader that just moved is sent the position its channel really has, also when the
    command changed nothing, and a fader whose strip has no channel is sent 0. So is a MIDI track's, whose volume and
    pan are MIDI controllers and not these parameters; its ring stays at 0 in the `pan` mode, too. MOTORS stops the
    faders, and on again they move to where they belong (p. 9).
  - The V-pots' **LED rings** (control changes 48 to 55, positions 1 to 11) show the assigned parameters: the pan as a
    single dot, with the center LED, bit 6, lit at the center; a parameter around zero from the center; everything else
    from the left; 0 for nothing.
  - The buttons' **LEDs** (notes on with velocity 127, 1 to blink, off with 0) follow the record arm, solo or listen, mute
    and the selected channel, which the surface keeps by its id; on the first device also the mode, FLIP, READ, WRITE,
    MOTORS, the transport, CYCLE, PUNCH, SMPTE and BEATS, and RUDE SOLO while any channel is soloed.
  - The **displays** (SysEx `F0 00 00 66 14 12 <offset> <text> F7`, model 15 for the devices after the first, which are
    extenders) show the page's title and number and the channels' names, or for the modes of one channel the parameters'
    names above the title. Each strip has seven characters, sent as one message when they change; names are shortened so
    that the numbers at their end stay. A V-pot that moves shows its value for two seconds, and NAME/VALUE (52) shows all
    values until it is pressed again (p. 16).
  - The **time display** of the first device (control changes 64 to 73) shows the cursor in bars and beats or, after
    SMPTE/BEATS (53), in timecode, which switches the project's time format too (pp. 48–49).

  A channel set shift, a setup change, `mackieControl.reset` and a `midi.changed` (the device may have been away) send
  everything again. What follows the time and not a command is up to `mackieControl.refresh`, which the engine posts about
  25 times a second while the cursor moves, a value is shown or REWIND or FAST FWD is held, and never without such a
  device. At most one `mackieControl.refresh` waits on the command thread at a time (#3243): while one waits, the cue
  thread leaves out the next ones, and the one run that follows brings the display up to date, also while the cursor
  winds on by the time that has passed.

## Not yet

- The connection handshake's SysEx messages, which only the oldest devices of the protocol ask for: the inputs hand on
  channel messages only.
- Of the V-pots' modes: loading plugins, strip modules and instruments (V-pot 3 of their first page), switching
  instruments off, the sends' pan and destination, the page that switches all sends of a channel (SHIFT and LAST,
  p. 24), the output and input busses of the routing, the cue sends (SHIFT and SENDS), the surround panner's other
  parameters (SHIFT and PAN), and an instrument's own quick controls.
- The navigation and zoom buttons in the active window (pp. 51–52): they always act on the project window, never on the
  mixer window or a focused editor. A second press of EDIT that closes the channel settings window (p. 50).
- The level meters in the display (SHIFT and SMPTE/BEATS), the SIGNAL LEDs and the relay click, the jog mode (SCRUB), the
  mixer's visibility configurations (1 to 8), the project window to the front (PROJECT), closing the active window (SHIFT
  and EDIT), the I/O busses as channel set (SHIFT and 7), and Smart Switch Delay for the user commands.
- The faders' touch and release messages (notes 104 to 111, on and off) say exactly how long a fader is held, so touch
  automation could write with `held` (#2873); they are read, but not used yet.
- Mackie HUI (Remote Control Devices pp. 53–63): its protocol differs in the faders' and buttons' messages and its
  displays.
- The Remote Control Editor for plug-in parameter layouts (reference manual pp. 1083–1087).

## Tests

`tests/mackiecontrol_tests.cpp`: the devices are added, changed, saved globally and removed, with refusals; the
faders, V-pots, buttons, bank and shift, the master fader, the transport buttons and the selected channel's event; two
devices as one surface; the MIDI input through the dummy backend while the engine renders; the faders, rings and LEDs
on a dummy MIDI output (changes from anywhere, undo, the channel set's shift, reset, a removed device); the fader
messages echoed back (a strip, the master, and a fader whose strip has no channel going back to 0); SELECT announcing
every press and following the project window's selection (`mackieControl.select`), with its LED following the channel
when tracks around it go away; the channel set held when channels go away, with fader 0 and ring 0 on empty strips; a
MIDI track's strip at fader 0 and ring 0, whatever its volume and pan are; a
refused button losing none of its batch; fader touch with Enable Auto Select; one movement as one undo step; the
displays with a moved V-pot's value and NAME/VALUE; the V-pots' modes; clicks and the display while automation
plays another value than the static one; FLIP, also with a plugin parameter in Hz, and MOTORS; the transport section with
the wheel, the locators, the markers, winding (which ends with the device) and the time display, also while the engine
plays by itself, with at most one `mackieControl.refresh` waiting while the command thread is held (#3243); the
master section; the user commands. All use dummy ports and the dummy device.
`tests/studiosetup_tests.cpp` drives the page: add, set ports, name, Enable Auto Select and user commands, apply, reset,
remove and OK, and opens the mixer with the MIXER button.
