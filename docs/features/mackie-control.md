# Mackie Control

Control surfaces that speak the Mackie Control protocol (#194, Remote Control Devices pp. 5–52, reference manual pp.
1078–1082) drive the mixer's channels, the transport and the main mix bus. The code is
`src/engine/midi/mackiecontrol.cpp` (the commands and what the devices' messages do) and
`src/engine/midi/mackiesurface.cpp` (what the V-pots are assigned to, and everything the devices show); the studio setup
page is `resources/ui/mackie-control.lua`.

- **Setup.** A device is added on the studio setup page ([studio-setup.md](studio-setup.md)) with a name, a MIDI input
  and output (None, or any port), Enable Auto Select, Relay Click (p. 46), Smart Switch Delay and its user commands.
  `mackieControl.list` returns the devices with their `id`, `name`, `input`, `output`, `autoSelect`, `relayClick`,
  `smartSwitchDelay` and `commands`, and the session state: `bank` (the channel set's first channel, as a position among
  the shown channels, from 0), `selected` (the selected channel's position, or null), the V-pots' `mode` with its `page`
  and `item`, and `flip`. `mackieControl.add`, `.set` and `.remove` change the list (at most 8 devices: a main unit and
  its extenders, whose eight strips follow the ones before them as one continuous surface), `mackieControl.reset` sends
  a device everything it shows again, as after the communication with it was interrupted (reference manual p. 1080), and
  `mackieControl.select` selects the channel of a track, as the app calls it when the project window's track selection
  changes, so that the SELECT buttons' LEDs follow it. The devices are saved globally in the settings folder
  (`mackie-controls.json`), not in the project; `bank` and `selected` are session state, the latter kept as the
  channel's id, so that it stays the selected one when tracks are added, moved or removed around it. The input ports are
  opened also when hidden from All MIDI Inputs, as the reference asks for its remote inputs (p. 1078). The events are
  `mackieControl.changed` (the list) and `mackieControl.selected` (the track of the channel a SELECT button or a touched
  fader selected, announced on every press, which the app selects in the project window, as with the generic remote's
  auto select).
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
    (channel 8) sets the main mix bus's volume the same way. A fader's touch and release (notes 104 to 111, and note 112
    for the master fader) tell exactly how long it is held (pp. 8, 1081): a touch selects its channel when the device has
    Enable Auto Select, and while the fader is held what it writes is held too (`held` of `mackieControl.setChannels`, as
    `parameter.set` and `bus.set` take it), so that the release is the punch out of its pass in touch mode (pp. 885, 894).
    Note 112 is the first device's master fader and nothing on the others, which have no master section.
    A fader that nobody holds can't tell when it is let go, so its pass goes on until a jump ends it.
    The release lets go of the control that the fader wrote, which the surface remembers per fader, not of the one that
    its strip shows: a bank shift, a page or mode change or FLIP while the fader is held shows another channel or
    parameter by then, and that lane's pass, perhaps from the mouse, goes on. A fader that wrote nothing lets nothing go,
    a release that ends no pass is no undo step, and the release joins the step of the drag that it ends. A device that
    goes away while its faders are held (`mackieControl.remove`, another input port) leaves them released, so that their
    lanes still write after the next jump: removing a device lets go of what they wrote at once, and a device that only
    lost its input port at the faders' next touch or release.
  - A **V-pot** is a control change 16 to 23: bit 6 of the value is the direction, the lower six bits the number of
    clicks. It changes what its mode assigns to it (below): each click is a step of a stepped parameter, else 1/64 of
    the parameter's range, which is the mixer's fader scale for volumes and send levels and logarithmic for frequencies.
    While automation plays the parameter, the first click of a movement starts from the played value, which the ring and
    the display show, as the controls on the screen do; the next ones go on from there, until a pause of 500 ms. A
    fader's movement moves the linked channels from the played value in the same way. A V-pot's push (notes 32 to 39)
    switches its channel's monitoring in the pan mode (p. 12).
  - The **REC, SOLO, MUTE and SELECT** buttons (notes 0 to 7, 8 to 15, 16 to 23, 24 to 31) switch the channel's record
    arm, solo, mute, or select it (pp. 11–12); the buttons act on their press, not their release. SHIFT and PROJECT (77)
    make the SOLO buttons listen buttons and back (p. 13).
  - The **transport section** (pp. 46–48): STOP, PLAY and RECORD (93, 94, 95) run `transport.stop`, `transport.play` and
    `transport.toggle` with `setting` `record`; STOP while the transport stands returns the cursor to where playback
    started. REWIND and FAST FWD (91, 92) move the cursor by a second and, while they are held, wind on as the transport
    bar's buttons do; with SHIFT they go to the project's start and end. LEFT and RIGHT (84, 85) go to the locators, and
    with SHIFT set them to the cursor. CYCLE (86) and PUNCH (87) switch the cycle and Punch In. PREVIOUS, ADD and NEXT
    (88, 89, 90) go to the markers around the cursor or add one there. The **transport wheel** (control change 60) moves
    the cursor by a sixteenth note a click, or by a frame while the time display shows timecode; the manual names no
    step. SCRUB (101) toggles the jog mode and its LED: while it is on, the wheel also starts playback and keeps it
    going until the wheel has stood still for 300 ms (p. 47). While the wheel is moving (playback it started or at most
    300 ms since its last click), clicks count from where the wheel last put the cursor, not from where playback ran on;
    otherwise they count from the cursor. The playback the wheel started stops at that place. Relay Click sets the
    device's own transport-button relay click with SysEx `F0 00 00 66 <model> 0A <on> F7`, on by default on the device,
    sent with the first feedback and when the option changes (p. 46).
  - The **master section** (pp. 13–14, 49–52): UNDO and REDO (70, 71; SHIFT and UNDO opens the edit history), SAVE (72;
    with SHIFT to a new version), REVERT (73), READ and WRITE (74, 75) for the selected track's automation, with SHIFT
    for all tracks', MIXER (78; with SHIFT it ends every listen), EDIT (51) for the channel settings, which opens the
    channel settings window for the selected track and a second press closes it (p. 50), SOLO DEFEAT (82; with SHIFT it
    ends every mute), MOTORS (79), and the navigation buttons (96 to 99), which press the keyboard's arrow keys Up,
    Down, Left and Right in the window that has the focus, as the manual gives them the arrow keys' function (p. 51):
    a focused key or drum editor transposes its selected notes or steps through them, the edit history undoes and
    redoes a step, a list or a drop-down list steps through its rows and options, and a key the user bound differently
    runs that command. After ZOOM (100) they zoom the focused view instead (p. 52). PROJECT (77) brings the project
    window to the front, and SHIFT and EDIT close the window that has the focus, as its close button does, which for
    the project window asks about unsaved changes and quits (pp. 50-51); while another program's window is in front,
    such as a plug-in's own editor, no window of the app's has the focus and SHIFT and EDIT closes nothing. The
    buttons' numbers and names are those of the layout the manual shows (p. 7), which puts SHIFT at the place of the
    protocol's ENTER button.
  - The **function buttons** F1 to F8 (54 to 61), the same with SHIFT, and the foot switches (102, 103) run the user
    commands assigned to them on the setup page (`commands` of `mackieControl.set`, reference manual p. 1082): any
    command that a key command can run, as `{type: "command"}` for one of the engine's and `{type: "uiCommand"}` for one
    of the user interface's. With Smart Switch Delay on (ms, 0 for never), a button whose command switches something,
    such as `transport.toggle`, held at least that long runs its command again when it is released, so the function
    stays on only while it is held (p. 1081); a command such as adding a marker or duplicating runs once.
  - What belongs to the user interface (SAVE, MIXER, EDIT, PROJECT, the zoom commands of the navigation buttons, user
    commands of type `uiCommand`) is announced as `mackieControl.uiCommand` with `command` and `parameters`, and the
    app runs it in the window that has the focus, with that window's innermost focus zone, as the keys it stands for
    do; the generic remote's commands run in the project window instead. The navigation buttons outside zoom mode
    press keys, so they are announced as `mackieControl.uiKey` with `keys` (`"Up"`, `"Down"`, `"Left"` or `"Right"`),
    and the app presses the key in the window that has the focus as the window system delivers the keyboard's
    (`ui::pressKey`, as `Automation::key` does), so that a focused editor, the edit history, a list and a key the user
    bound differently all follow. A command that is refused, such as a STOP while the recording is locked, is logged
    and loses none of the messages around it.
  - A run of messages changes the channels in one undo step of `mackieControl.setChannels` (an edit named Remote
    control, one movement one step, as the generic remote's are, #2936), each change a `parameter.set`, `channel.set` or
    `bus.set`, writing automation as the reference does (p. 1081), with `held` false (#2873). A change the channel
    doesn't have — record arm on a group or effect channel, listen on a MIDI channel — is skipped, so that the rest of
    the batch still applies, and so is one that `channel.set` refuses: a route or a send whose channel or destination is
    gone, or one that would close a loop, also when two turns of one call make it together.
- **The V-pots' modes** (pp. 15–45). The ASSIGNMENT section's buttons and those of the master section choose the mode,
  whose button is lit, or blinks for the one with SHIFT. The CHANNEL buttons (48, 49) turn its pages, with SHIFT to the
  first and the last. The modes that belong to the selected channel or to one plugin use the V-pots of all devices, from
  left to right.

  | Button (note) | Mode | Pages |
  | --- | --- | --- |
  | PAN (42) | `pan` | left-right; front-rear of channels with a surround panner |
  | FIRST (40) | `routing` | the output bus, monitoring, the input bus, the input gain and the phase |
  | LAST (41) | `sends`: the selected channel's | levels, on, pre-fader and destinations, then the next sends |
  | SHIFT + LAST | `channelSends`: one send of each channel, the next with each press | level, on, pre-fader, pan, bus destination, all |
  | EQ (44) | `eq` | the bands' frequency and gain; a push switches a V-pot to the band's quality or switch |
  | SHIFT + EQ | `eqPages` | the same on two pages |
  | DYN/FX/AUX (45) | `strip` | V-pot 1 picks gate, compressor or limiter, V-pot 2 switches it; then parameters |
  | PLUG-INS (43) | `inserts` | V-pot 1 selects the insert slot, V-pot 2 switches the plugin; then its parameters |
  | SENDS (76) | `effectInserts` | the same for the first insert of the effect channel that V-pot 1 selects |
  | SHIFT + SENDS | `cueSends`: a cue send of each channel, next cue mix each press | level, on, pre-fader, pan, all |
  | MASTER (81) | `masterInserts` | the same for the main mix bus's inserts |
  | INSTRUMENT (80) | `instrument` | the selected channel's instrument; then its parameters |
  | SHIFT + INSTRUMENT | `instruments` | V-pot 1 selects one of all instruments; then its parameters |
  | SHIFT + PLUG-INS or MASTER | `quickControls` | the selected track's quick controls |

  A V-pot that picks a destination, such as a channel's output bus or the bus a send goes to, steps to the next or the
  previous one and holds at the first and the last; a destination the channel's audio would come back from is no
  choice at all, and neither is a place that `channel.set` refuses: an output that one of the channel's direct routing
  slots already has (no slot may repeat another's destination, #108), and the panning of a send whose panner follows
  its channel's, whose V-pot does nothing and shows the channel's pan. A track records from an input bus, and from an
  output bus, a group or an effect channel whose audio it plays while it monitors (reference manual pp. 472-473): the
  input busses come first, then the output ones, then the group, effect and folder channels. Only an audio track has an
  input, so the other channels' input bus page has nothing to turn. A destination that the choices don't have, such as
  a bus's child or a plugin's side-chain input, shows its own name in place of the page's, and a click goes on from
  there to the first destination or, to the left, back to none. FLIP (50) switches the faders' and the V-pots'
  functions: the faders then set the mode's parameters, the V-pots the volumes.

  The choices are the shown page's own, and the sends of one channel share one list: the modes build only what the page
  shows, once for a channel rather than once per V-pot, and one walk over the project's routing answers all of its
  destinations (`RoutingReach`, `src/engine/document/document.h`), so that a feedback stays as cheap as a fader step
  needs.
- **Feedback.** After every command that announced something, each device with an output gets what changed since it last
  got it (and nothing runs when no device has an output):
  - The **motor faders** (pitch bends on the strips' channels, and the master on 8 of the first device) follow the
    channels' volumes and what the automation plays (`ProjectModel::controlledParameters`), on the mixer's fader scale.
    With FLIP they stand where the V-pot's value is, also for a cell that has no parameter of its own: at a send's
    panning ((value + 1) / 2), at a place among its destinations (the choice's index over the count less one), and at a
    cue send's level on the fader scale or its panning.
    The master fader follows the main mix bus's volume lane when its automation plays and the static volume otherwise
    (#3214). They are a closed servo loop (the protocol's MIDI implementation): the host sends each fader message back,
    or the fader returns to its old place, so a fader that just moved is sent the position its channel really has, also
    when the command changed nothing, and a fader whose strip has no channel is sent 0. So is a MIDI track's, whose
    volume and pan are MIDI controllers and not these parameters; its ring stays at 0 in the `pan` mode, too. MOTORS
    stops the faders, and on again they move to where they belong (p. 9).
  - The V-pots' **LED rings** (control changes 48 to 55, positions 1 to 11) show the assigned parameters: the pan as a
    single dot, with the center LED, bit 6, lit at the center; a parameter around zero from the center; everything else
    from the left; 0 for nothing.
  - The buttons' **LEDs** (notes on with velocity 127, 1 to blink, off with 0) follow the record arm, solo or listen,
    mute and the selected channel, which the surface keeps by its id; on the first device also the mode, FLIP, READ,
    WRITE, MOTORS, the transport, CYCLE, PUNCH, SCRUB, SMPTE and BEATS, and RUDE SOLO while any channel is soloed.
  - The **displays** (SysEx `F0 00 00 66 14 12 <offset> <text> F7`, model 15 for the devices after the first, which are
    extenders) show the page's title and number and the channels' names, or for the modes of one channel the parameters'
    names above the title. Each strip has seven characters, sent as one message when they change; names are shortened so
    that the numbers at their end stay. A V-pot that moves shows its value for two seconds, and NAME/VALUE (52) shows
    all values until it is pressed again (p. 16). After a meter mode change the device ignores its display for about 600
    ms: the text waits until 600 ms after the next refresh, at the start, after SHIFT and SMPTE/BEATS, after
    `mackieControl.reset` and when the device comes back (`midi.changed`).
  - The **level meters and SIGNAL LEDs** (pp. 11, 14): each strip's channel gets its meter level as a channel pressure
    message `D0 <strip << 4 | level>`, from 0 for silence through 12 below 0 dBFS, so the hardware lights the SIGNAL LED
    above the REC button and its meter while the channel has signal (below -70 dBFS it is 0, then -44 to 0 dBFS in
    twelve steps). The device lowers its bars by itself, so every level above 0 is sent again with each refresh. Each
    channel's meter mode is sent as SysEx `F0 00 00 66 <model> 20 <strip> <mode> F7`: mode 1 enables the SIGNAL LED and
    mode 5 adds the LCD level meter, which SHIFT and SMPTE/BEATS (53) switch on and off (p. 14); `F0 00 00 66 <model> 21
    01 F7` selects vertical bars.
  - The **time display** of the first device (control changes 64 to 73) shows the cursor in bars and beats or, after
    SMPTE/BEATS (53), in timecode, which switches the project's time format too (pp. 48–49).

  A channel set shift, a setup change, `mackieControl.reset` and a `midi.changed` (the device may have been away) send
  everything again, except the meter modes, which go out only when they differ from what the device last got (and again
  on a reset, a return or a new output, when the device may have lost them), so a channel set shift sends no mode and
  its names at once. `mackieControl.refresh` sends the time display and the levels each time, and the rest only when a
  value leaves the display or the display text that waited after a meter mode change is due; it sets the end of that
  wait to its own now plus 600 ms. The engine posts it about 25 times a second while a device has an output, a held
  button winds or the jog wheel started playback (and never otherwise). At most one `mackieControl.refresh` waits on the
  command thread at a time (#3243): while one waits, the cue thread leaves out the next ones, and the one run that
  follows brings the display up to date, also while the cursor winds on by the time that has passed.

## Not yet

- The connection handshake's SysEx messages, which only the oldest devices of the protocol ask for: the inputs hand on
  channel messages only.
- Of the V-pots' modes: loading plugins, strip modules and instruments (V-pot 3 of their first page), switching
  instruments off, the surround panner's other parameters (SHIFT and PAN), and an instrument's own quick controls.
- Of the destinations that a V-pot picks: a bus's separate speakers and its child busses, and the side-chain inputs of
  plugins, which the displays can't tell apart. A channel that plays into one shows it, and its V-pot turns on from
  there, but the list has no way back into it.
- Zooming in the mixer window (p. 52): the mixer has no zoom commands, so ZOOM's navigation buttons there act on the
  project window, and leave the mixer's strips' size alone. Its Left and Right do select its channels
  (docs/features/mixer-window.md).
- Closing a plug-in's own editor with SHIFT and EDIT: its editor is a window of the host process's, which no window of
  the app's is focused in, so the button closes nothing rather than the window that had the focus last. Closing it
  needs the plug-in host to report which of its frames is active.
- The mixer's visibility configurations (1 to 8) and the I/O busses as channel set (SHIFT and 7).
- Mackie HUI (Remote Control Devices pp. 53–63): its protocol differs in the faders' and buttons' messages and its
  displays.
- The Remote Control Editor for plug-in parameter layouts (reference manual pp. 1083–1087).

## Tests

`tests/mackiecontrol_tests.cpp`: the devices are added, changed, saved globally and removed, with refusals; the faders,
V-pots, buttons, bank and shift, the master fader, the transport buttons and the selected channel's event; two devices
as one surface; the MIDI input through the dummy backend while the engine renders; the faders, rings and LEDs on a dummy
MIDI output (changes from anywhere, undo, the channel set's shift, reset, a removed device); the fader messages echoed
back (a strip, the master, and a fader whose strip has no channel going back to 0); SELECT announcing every press and
following the project window's selection (`mackieControl.select`), with its LED following the channel when tracks around
it go away; the channel set held when channels go away, with fader 0 and ring 0 on empty strips; a MIDI track's strip at
fader 0 and ring 0, whatever its volume and pan are; a refused button losing none of its batch, and refused routes and
sends losing none of it either, with the input bus page of a group's strip and a linked send's pan; fader touch with
Enable Auto Select; the faders' touch and release writing touch automation, on a strip and on the master fader, with a
fader that nobody held writing on, a release that is the whole call keeping what its punch out wrote (the point past
it, the return to the old curve) and joining the drag's undo step, and a release that ends no pass recording none; a
FLIP fader letting go of the send that it wrote, a fader keeping the pass of the strip that the bank shift shows, and
one whose device lost its input port writing unheld after a cycle jump; note 112 of another device letting nothing go;
a release without its target or bus refused; one movement as one undo step; the displays with a moved V-pot's value and
NAME/VALUE; the V-pots' modes; the sends' panning and the bus each send goes to, in both sends modes, held at the first
and the last choice, and two clicks of one call moving two choices; the routing's output and input busses, with the
monitoring, the input gain and the phase on their own pages, the output busses that a track records from and a child bus
that the list doesn't have, and a destination that a direct routing slot holds stepping past; clicks and the display
while automation plays another value than the static one; FLIP, also with a plugin parameter in Hz, with a send's pan
and destination and with a cue send's level and pan, and MOTORS;
the transport section with the wheel, the locators, the markers, winding (which ends with the device) and the time
display, also while the engine plays by itself, with at most one `mackieControl.refresh` waiting while the command
thread is held (#3243); the master section, with PROJECT announcing the project window to the front and SHIFT and EDIT
the active window to close, and the navigation buttons, which press the arrow keys: they step the focused editor's
selection, transpose its selected notes and leave the project window's track selection alone
(`tests/midieditorkeys_ui_tests.cpp`), undo and redo a step in the edit history (`tests/historypanel_tests.cpp`),
select the channel before and after the selected one in a mixer (`tests/mixerwindow_tests.cpp`), and zoom in zoom mode,
where a mixer has none; a SHIFT and EDIT while another program's window has the keyboard focus closing nothing
(`tests/shell_tests.cpp`); the user commands; the master fader following the main mix bus's volume lane
and returning to its static value when the lane stops reading; the level meters and SIGNAL LEDs, the meter levels sent
again on every refresh, and the meter mode switched by SHIFT and SMPTE/BEATS; the display text held back after a meter
mode change, a reset and a device that comes back, with no mode sent on a channel set shift; Relay Click setting the
device's relay click; Smart Switch Delay for commands that switch something; the all-sends page of SHIFT and LAST; the
cue sends page of SHIFT and SENDS; SCRUB's jog mode, counting from the wheel's last place while it moves and from the
cursor otherwise, and stopping at the wheel's place; a device with only an input winding and ending its jog playback.
All use dummy ports and the dummy device. `tests/studiosetup_tests.cpp` drives the page: add, set ports, name, Enable
Auto Select, Relay Click, Smart Switch Delay and user commands, apply, reset, remove and OK, opens the mixer with the
MIXER button, opens and closes the channel settings window with EDIT, brings the project window in front of the mixer
with PROJECT and closes the window with the focus with SHIFT and EDIT.
