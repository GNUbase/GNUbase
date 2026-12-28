# Joystick

A joystick moves the surround panner of the focused channel while its trigger is held (#194, reference manual pp. 831,
1087). The engine's commands are `src/engine/document/joystick.cpp`; the app reads SDL's joysticks in
`src/ui/joystickinput.cpp` and the Studio Setup page is `resources/ui/joystick.lua`.

- **Devices and Studio Setup** (p. 1087). The app polls SDL for connected joysticks and reports them with
  `joystick.devices`, each with its `id` (the device's GUID) and `name`; the connected list is session state.
  `joystick.list` returns them each with `enabled`, and `track`, the focused track. A joystick is active by default;
  `joystick.set` with `device` and `enabled` switches it, saved globally in the settings folder (`joystick.json`, by
  device id), so it stays off when the joystick is connected again. The Studio Setup page Joysticks shows each
  connected joystick with its Enabled check box; Apply and OK send changed switches, and Cancel drops them.
  `joystick.changed` announces the list.
- **Input** (p. 831). The app reads the joystick's first button as its trigger and its first two axes as left-right and
  rear-front, and calls `joystick.input` with `device`, `trigger`, `pan` (-1 left to 1 right) and `front` (-1 rear to
  1 front) when they change. The focused track (the project window's selected track, sent by the app as
  `joystick.focus`) moves only while its channel has the surround panner ([surround.md](surround.md)); a deactivated
  joystick or a channel without the surround panner does nothing. The panner goes to `pan` and `surround.front`; one
  press of the trigger is one undo step named Joystick control, and releasing the trigger releases the panner's
  automation as a mouse release does. `joystick.input` returns `applied`, whether the panner moved; the same position
  or a released trigger changes nothing.
- **Tests:** `tests/joystick_tests.cpp` covers the device list, the saved switches, the focused surround panner, the
  undo step per trigger press and the refusals; `tests/studiosetup_tests.cpp` drives the Studio Setup page and the
  app's selection focus.
