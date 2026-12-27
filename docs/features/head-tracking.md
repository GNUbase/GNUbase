# Head tracking

Turning the monitored Ambisonics sound field with the listener's head (#190, reference manual pp. 862–866). The
Ambisonics formats, the surround panner and the decoder's settings are in [surround.md](surround.md).

## In the engine

- **Orientation** (`src/engine/audio/headtracking.h`). `HeadOrientation` holds the head's rotation in degrees: yaw turns
  the head to the right, pitch up and roll towards the right shoulder, the sense of `ambisonicsRotation`. The
  orientation is read by the audio thread without waiting, like the transport's position: the command thread and the
  OSC receiver thread write it, and the decoder reads it once per block. `headTracking.get` returns the state now:
  `device`, `port`, `yaw`, `pitch`, `roll` and `listening`, whether the OSC server is open.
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
  `/SceneRotator/roll` with `,f`, each changing one angle, and `/SceneRotator/quaternions` with `,ffff` (w, x, y, z),
  and the quaternion messages `/quaternions` (Unity: w, -y, z, -x) and `/quaternion` (AmbiX: w, -x, y, z) with `,ffff`.
  Quaternions are the head's orientation in Ambisonics' axes (x to the front, y to the left, z up) from the head to the
  room; the engine takes the inverse for the sound field's turn. Unrelated and damaged messages change nothing. A port
  that cannot be opened is logged and leaves `listening` false.
- **Decoder** (`Panner::Decoder`, pp. 860–861). The decoder's settings `decoderHeadTracking` (default off),
  `decoderYaw`, `decoderPitch` and `decoderRoll` (degrees, default 0) are parameters of the channel strip (ids 102 to
  105), saved with the project, undone and automated like its other settings. With `decoderHeadTracking` on, the
  decoder turns the sound field by the head tracking orientation; off, by its yaw, pitch and roll, which the values
  blend between while the switch glides. The turn comes after the flips and Front Focus and before decoding, so a
  sector that Follow Head follows is in the room while the hearing turns. A setting that changes glides along its ramp
  as the flips and the focus matrix do; an orientation the OSC server sends at once.
- **Follow Head.** With `decoderFollowHead` on, the Front Focus sector points where the listener faces, the direction
  that `ambisonicsHeadDirection(yaw, pitch, roll)` gives for the effective head angles: the head tracking orientation
  where `decoderHeadTracking` is on, the decoder's yaw, pitch and roll otherwise.

## In the app

The Head Tracking window (Studio > Head Tracking, pp. 862–863) is not built yet; the engine commands above are what it
uses, and the UI keeps no head tracking state of its own.

## Not yet

The Head Tracking window's manual controls and device list, tracking devices other than the OSC server (VR controllers
and 3D mice), "Enable Head Tracking" for sending tracking data to a 360-degree video player, head-locked signals via
the decoder's side-chain, binaural decoding with head-related transfer functions (built in and from SOFA files), and
remote control of a 360-degree video player (pp. 862–869).

## Checks

- `tests/headtracking_tests.cpp`: the OSC head tracking message formats and the IEM single angles, damaged and
  unrelated messages, quaternions and the Unity and AmbiX quaternion messages, `headTracking` commands with reset and
  recenter, and the OSC server over loopback UDP including recentering, resetting and switching the device off.
- `tests/surround_tests.cpp`: the facing direction that Follow Head uses, the decoder's yaw, pitch and roll turning
  the sound field, head tracking turning it and Follow Head's sector, a yaw change gliding while playing, the decoder's
  parameter list, and its settings undone and saved.
