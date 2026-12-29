# Joystick

A joystick moves the surround panner of the focused channel while its trigger is held (#194, reference manual pp. 831,
1087). The engine's commands are `src/engine/document/joystick.cpp`; the app reads SDL's joysticks in
`src/ui/joystickinput.cpp` and the Studio Setup page is `resources/ui/joystick.lua`.

- **Devices and Studio Setup** (p. 1087). The app polls SDL for connected joysticks and reports them with
  `joystick.devices`, each with its `id` (the device's GUID, with `#2`, `#3` and so on added to equal ones) and `name`;
  the connected list is session state. `joystick.list` returns them each with `enabled`, and `track`, the focused track.
  A joystick is active by default; `joystick.set` with `device` and `enabled` switches it, saved globally in the
  settings folder (`joystick.json`, by device id), so it stays off when the joystick is connected again. The Studio
  Setup page Joysticks shows each connected joystick with its Enabled check box; Apply and OK send changed switches,
  and Cancel drops them. The page follows the engine's list again after Apply, showing a joystick that connects or a
  switch changed elsewhere while the dialog is open. `joystick.changed` announces the list.
- **Input** (p. 831). The app reads the joystick's first button as its trigger and its first two axes as left-right and
  rear-front, with the front axis positive forward, and calls `joystick.input` with `device`, `trigger`, `pan` (-1
  left to 1 right) and `front` (-1 rear to 1 front) when they change. Joystick input follows SDL's default, so it
  stops while no GNUbase window has the focus. The focused track (the project window's selected track, sent by the app
  as `joystick.focus`) moves only while its channel has the surround panner ([surround.md](surround.md)); a deactivated
  joystick or a channel without the surround panner does nothing. The channel is the focused track's when the trigger
  is pressed, and the moves and the release stay on that channel until the trigger is up, also when the focus changes
  meanwhile or the channel loses the surround panner. The panner goes to `pan` and `surround.front`; one press of the
  trigger is one undo step named Joystick control, and releasing the trigger releases that channel's panner automation
  as a mouse release does. `joystick.input` returns `applied`, whether the panner moved; the same position or a
  released trigger changes nothing.
- **Tests:** `tests/joystick_tests.cpp` covers the device list, the saved switches, the focused surround panner, the
  undo step per trigger press, the channel kept from the press when the focus changes during a touch-mode write pass,
  and the refusals; `tests/joystickinput_tests.cpp` drives SDL's virtual joysticks: the front axis direction, press and
  release, a joystick pulled out while held, and two equal joysticks' ids; `tests/studiosetup_tests.cpp` drives the
  Studio Setup page, following changes after Apply, and the app's selection focus.
