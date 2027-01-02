# Head tracking

Turning the monitored Ambisonics sound field with the listener's head (#190, reference manual pp. 862–866). The
Ambisonics formats, the surround panner and the decoder's settings are in [surround.md](surround.md).

## In the engine

- **Orientation** (`src/engine/audio/headtracking.h`). `HeadOrientation` holds the head's rotation in degrees: yaw turns
  the head to the right, pitch up and roll towards the right shoulder, the sense of `ambisonicsRotation`. The
  orientation is read by the audio thread without waiting, like the transport's position: the command thread and the
  OSC receiver thread write it, and the decoder reads it once per block. `headTracking.get` returns the state now:
  `device`, `port`, `yaw`, `pitch`, `roll` and `listening`, whether the OSC server is open. The angles are wrapped to
  -180 to 180 degrees.
- **Commands.** `headTracking.set` sets the tracking device (`none` or `osc`), the OSC server's port and the
  orientation's yaw, pitch and roll, each when given. The device and port are the user settings `headTracking.device`
  (default `none`) and `headTracking.port` (default 7000), so they stay after a restart. The orientation stays until the
  next OSC message or command. `headTracking.reset` sets all three angles to zero, and `headTracking.recenter` makes
  the current yaw the center so that later turns are relative to it, keeping pitch and roll; they are the Head Tracking
  window's Reset and Recenter buttons. Each changes state without an undo step and announces `headTracking.changed`
  with the state that `headTracking.get` returns.
- **OSC server.** With `device` `osc`, the engine opens a UDP socket on 127.0.0.1 at `port` and a receiver thread reads
  its messages until the device changes or the engine stops. It accepts the formats of reference manual p. 863, all in
  degrees: `/head_pose` with `,fff` (pitch, yaw, roll) or `,iffffff` (a user id, a position and then pitch, yaw, roll),
  `/rotation` with `,fff` (pitch, yaw, roll), the IEM format's `/SceneRotator/yaw`, `/SceneRotator/pitch` and
  `/SceneRotator/roll` with `,f`, each changing one angle, and the quaternion messages `/SceneRotator/quaternions`
  (IEM) and `/quaternion` (AmbiX) with `,ffff` (w, -x, y, z) and `/quaternions` (Unity: w, -y, z, -x). The quaternions
  use axes with x to the front, y to the right and z down, as the manual gives them. The IEM and AmbiX messages are the
  scene's turn, the inverse of the head's, and the Unity one is the head's, whose y points up and whose turns are
  left-handed; the engine converts them to Ambisonics' axes (x to the front, y to the left, z up) and turns the sound
  field accordingly. The IEM single angles agree with its quaternions: a positive roll raises the left side, which is a
  head tilted to the left. Unrelated and damaged messages change nothing. A port that cannot be opened is logged and
  leaves `listening` false, and asking for that same port again once it is free opens it, as a user who quit the program
  that held it does. An orientation that a message changes is announced as `headTracking.changed` at most every
  50 ms, with the last change following a pause, so the Head Tracking window shows it while it arrives.
- **Decoder** (`Panner::Decoder`, pp. 860–861). The decoder's settings `decoderHeadTracking` (default off),
  `decoderYaw`, `decoderPitch` and `decoderRoll` (degrees, default 0) are parameters of the channel strip (ids 102 to
  105), saved with the project, undone and automated like its other settings. With `decoderHeadTracking` on, the decoder
  turns the sound field by the head tracking orientation; off, by its yaw, pitch and roll, which the values blend
  between while the switch glides. The turn comes after the flips and Front Focus and before decoding, so a sector that
  Follow Head follows is in the room while the hearing turns, and with Headphones on it comes before the binaural
  convolution too ([surround.md](surround.md)). A setting that changes glides along its ramp and an orientation the OSC
  server sends or a `headTracking` command sets glides over 5 ms, as the flips and the focus matrix do. The turn and
  focus matrices start as identity, so a channel that starts decoding does not fade in from silence.
- **Follow Head.** With `decoderFollowHead` on, the Front Focus sector points where the listener faces, the direction
  that `ambisonicsHeadDirection(yaw, pitch, roll)` gives for the effective head angles: the head tracking orientation
  where `decoderHeadTracking` is on, the decoder's yaw, pitch and roll otherwise.
- **Head-locked signals.** A signal that the listener's head must not turn, such as background music, goes into the
  decoder's side-chain input: `channel.set`'s `decoderSideChain` on the decoding channel names the channel whose
  post-fader audio the decoder adds to its output unturned, at the `decoderHeadLock` gain (reference manual pp. 861,
  865, [surround.md](surround.md)).
- **Exports and renders in place.** Each render job has an engine of its own whose head tracking stays at zero, so the
  field is unturned there even where `decoderHeadTracking` is on. The listener's head is not part of the mix, and a
  render gives the same file every time. The head-locked signal is in the mix where it is, as it doesn't turn.

## In the app

- **Head Tracking window** (`resources/ui/head-tracking.rml`, pp. 862–863): Studio > Head Tracking
  (`window.headTracking`) opens or closes it, in a window of its own that workspaces keep. Yaw, Pitch and Roll set the
  orientation in degrees through `headTracking.set` and follow the changes as the OSC server receives them; Reset and
  Recenter run `headTracking.reset` and `headTracking.recenter`. Tracking Device chooses None or OSC Server, and Port
  sets the OSC server's UDP port, enabled along with Recenter while OSC Server is chosen. While OSC Server is chosen
  and the server cannot open its port, a message below the rows names the port, and goes once it listens. The window
  keeps no head tracking state of its own.

## Not yet

Tracking devices other than the OSC server (VR headsets and 3D mice, which a bridge program turns into OSC messages),
and the window's Rescan Connected Devices and Keep Inactive Devices Initialized: the OSC server is the one source of
tracking data, so there is no other device to choose, nothing to rescan for, and no second device to keep initialized.
Sending the tracking data on to a 360-degree video player, which Enable Head Tracking does, and controlling that player
(pp. 862–869) are left out as well, as the manual calls that player deprecated.

## Checks

- `tests/headtracking_tests.cpp`: a test for each OSC message format of p. 863 — the simple and the complex HeadPose,
  `/rotation`, the IEM format's single angles, the IEM and AmbiX quaternions and Unity's —, with known turns (the IEM
  single angles against their quaternions, and the Unity head turned right and looking down), the quaternion conversion
  on its own, and damaged and unrelated messages; the port the OSC server listens on, which the `headTracking` commands
  set and which moves the server, and a port that another program holds; `headTracking` commands with reset and
  recenter; the angles wrapping into range; and the OSC server over loopback UDP including recentering, resetting,
  switching the device off, and the `headTracking.changed` events the server announces.
- `tests/headtracking_ui_tests.cpp`: Studio > Head Tracking opens and closes the window; its yaw, pitch and roll
  fields, Reset and Recenter, tracking device choice and port; the OSC server's changes arriving in the window, the
  controls disabled without a device, the message while another program holds the port and its going for a free one,
  and the window in pseudo mode.
- `tests/surround_tests.cpp`: the facing direction that Follow Head uses, the decoder's yaw, pitch and roll turning the
  sound field, head tracking turning it and Follow Head's sector, a first turn gliding from no rotation, a yaw change,
  head tracking change and Follow Head sector gliding while playing, a yaw of 90 degrees turning a front source to one
  ear with Headphones on, exports staying unturned, the decoder's parameter list, and its settings undone and saved;
  and a head-locked signal of the decoder's side-chain staying where it is while the field turns.
