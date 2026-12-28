# Controller surfaces

A controller surface is a MIDI controller that GNUbase knows (#193, reference manual pp. 1014-1048): a Lua script
describes its knobs, faders and buttons, the messages they send and what they do, so that a device works as soon as it
is plugged in. Users map its controls to other functions without touching the script. The engine's part is
`src/engine/midi/controllersurfaces.cpp`; `src/scripting/controllerscripts.cpp` runs the scripts.

The [generic remote](generic-remote.md) is one table for one input, set up by hand. Surfaces are for several devices at
once, each with ports, controls and mapping pages of its own, and with scripts that can be passed on.

## Scripts

Every `.lua` file directly in the folder `controllers` of the settings folder ([settings.md](settings.md)) is a
controller script, for example `%APPDATA%\GNUbase\controllers\acme-mini.lua`:

```lua
local surface = {
	vendor = "Acme", model = "Mini", creator = "Me",
	detect = {input = "Acme Mini", output = "Acme Mini"},
	controls = {
		{name = "Mute", type = "button", x = 0, y = 1, message = {status = "note", number = 36}},
		{name = "Next Page", type = "button", x = 1, y = 1, message = {status = "note", number = 37}},
	},
	pages = {{name = "Volume", mappings = {}}, {name = "Pan", mappings = {}}},
}
for i = 1, 8 do
	local name = "Knob " .. i
	table.insert(surface.controls, {name = name, type = "knob", x = i - 1, y = 0,
		message = {status = "cc", number = 20 + i}})
	for _, page in ipairs(surface.pages) do
		page.mappings[name] = {mode = "pickup",
			target = {type = "parameter", channel = i - 1, target = {type = page.name:lower()}}}
	end
end
for _, page in ipairs(surface.pages) do
	page.mappings["Mute"] = {mode = "toggle", target = {type = "parameter", target = {type = "mute"}}}
	page.mappings["Next Page"] = {target = {type = "page", step = 1}}
end
gnubase.controllerSurface.define(surface)
```

- **When they run.** `scripting::ControllerScripts` runs them one after the other when GNUbase starts with its windows
  or as an MCP server, and again on `controllerSurface.reload` (Reload Scripts, p. 1018). A script defines its surfaces
  and ends; from then on the engine does the work, so no Lua runs when a control moves. A run with `--script` leaves
  them out.
- **Where they run.** On a thread of their own, each in a Lua state of its own with every engine command (generated from
  the command registry, as in all Lua), but in the sandbox: no files, processes, `require` or bytecode. A script that
  runs longer than 5 s is stopped, also while it waits with `gnubase.waitFor`.
- **Which run.** Only those that the user put into the folder. A project brings no controller scripts, so opening one
  never runs any (CLAUDE.md, rule 8).
- **What went wrong.** `controllerSurface.list` has the scripts of the last run, each with its error and what it
  printed. The surfaces of a script that failed before it defined them, or that is gone, go; those that are defined
  again replace the old ones. Two scripts can't define the same surface: the second one fails.
- **Without a script.** Any client can call `controllerSurface.define`, such as an AI agent over MCP. Such a surface
  stays until GNUbase ends.

## A surface

- **Name.** `vendor/model`, by which every command names it and by which the user's settings are kept.
- **Ports.** `detect` has parts of the port names, `input` and `output`; the first present ports whose names contain
  them are the surface's, looked up again when ports come and go. `controllerSurface.set` with `input` or `output`
  chooses a port (a key `backend/in/id`, or empty for none), and null goes back to detecting. The input is opened also
  when it is hidden from All MIDI Inputs. Set the same port to None for the other remote controls, or both act
  (p. 1018).
- **Controls** have a `name`, a `type` (`knob`, `fader`, `button`, `pad`, `pitchbend`, `modulation`, `encoder`, `lamp`,
  `keys`, `panel`, pp. 1029-1030), a place (`x`, `y`, `width`, `height`) for the surface's picture, `transmit` and a
  `message`. `keys` and `panel` are only drawn. A push encoder, an X/Y pad or a joystick is two controls.
- **Messages** (p. 1031): `status` is `note`, `cc`, `cc14` (a controller 0 to 31 with its low byte 32 above it), `nrpn`,
  `pitchBend`, `channelPressure` or `polyPressure`; then `channel` (0 to 15), `number`, `minimum` and `maximum`. The
  `valueMode` of a `cc` is `absolute` or one of the reference's three relative modes for endless encoders.
- **Pages.** One mapping page is active, and it stays active when the scripts run again; it isn't saved. The script's
  pages are factory pages, which can't be renamed or removed. A user's mapping on one lies over the script's until it is
  removed (p. 1038). Users add pages of their own, empty or as a copy.

## Mappings

`controllerSurface.map` maps a control on a page, with the same fields as in a script:

- **Target.** `{type = "parameter", channel, target}` is a channel parameter as `parameter.list` names it. `channel` is
  the channel's position among the mixer's channels, as for the generic remote, or nil for the focused track (Focus
  Mode, p. 1037), which is the generic remote's (`genericRemote.focus`): the track selected in the project window.
  `{type = "command", command, parameters}` runs any engine command and `{type = "uiCommand", command, parameters}` one
  of the user interface (`app::AppUi::followGenericRemote`). `{type = "page", page}` shows a page and
  `{type = "page", step}` goes that many pages on, around the end.
- **Mode** (pp. 1036-1037). `jump` sets the parameter at once. `pickup` waits until the control reaches the parameter's
  value. `scaled` moves the parameter by the share of the way that the control has left to its end, so that both meet.
  `toggle` switches between `minimum` and `maximum` with each press. A parameter changed from elsewhere has to be
  picked up again, and so has everything on another page. `pickup` and `scaled` are for controls that stay where the
  user left them. They compare with the last position that the control sent itself, not with where the feedback
  moved it, so a control that follows the feedback, such as a motor fader or an encoder with an LED ring, uses `jump`,
  or `transmit = false`.
- **Range.** `minimum` and `maximum`, from 0 to 1, are the part of the parameter's range that the control covers;
  `minimum` above `maximum` inverts it, and both the same make a button that sets one value.
- **Presses.** Commands, pages and `toggle` act on a press: a value above the minimum of a button or pad, a knob or
  fader that comes into its upper half, or an encoder's turn to the right. Each `note` or `cc` above the minimum is a
  press, for buttons that send no release. The other messages of a button or pad can come several times in one press
  (both bytes of a `cc14` or `nrpn`, a pad's pressure), so they press only when the value leaves the minimum.

What the user changed (ports, enabled, pages and mappings) is saved globally in the settings folder
(`controller-surfaces.json`), by surface, and stays there while no script defines the surface. A mapping of a control
that the script no longer has is kept for when it comes back.

## Input and feedback

- **Input.** The audio thread queues the channel messages of the surfaces' inputs, as for the generic remote, and the
  cue thread (or `audio.render` offline) sends them in batches to `controllerSurface.remoteInput` on the command thread.
  With `surface`, a client moves a surface's controls without the device. Parameters change with
  `controllerSurface.setParameters`, an edit named Remote control: one movement is one undo step
  (`ProjectModel::remoteMovement`), and the changes write automation, with `held` false (#2873).
- **Feedback** (Transmit to Hardware, p. 1032). After every command that announced something, each control with
  `transmit` whose mapping is a parameter gets the parameter's value on the surface's output when the device shows
  another one, as the message that the control itself would send: motor faders, LED rings and lights follow changes from
  anywhere, undo, the page and what the automation plays. What a control sent itself doesn't come back. A control that
  loses its parameter with the page goes to its minimum. Everything is sent again when the ports change.
- **Events.** `controllerSurface.changed` with the surface, or null for any; `controllerSurface.touched` with the control
  that moved last (Last Touched Control, p. 1017); `controllerSurface.failed` when a mapped command fails;
  `controllerSurface.uiCommand` for the app; and `controllerSurface.reload` for what runs the scripts.

## Not yet

- The user interface: the surfaces in the lower zone, the mapping assistant with the functions browser and Pick for
  mapping, the surface editor with its MIDI learn, the controller manager and the script messages in a console.
- Focus quick controls with their focus setup and lock (pp. 1039-1041), and banks of channels that a button moves on.
- Mappings that are saved with the project (Project scope, p. 1038).
- Import and export of a script with its mappings and setup information (pp. 1021, 1045), deleting scripts, and scripts
  that come with GNUbase.
- Scripts that go on running: handlers for a control's movements, SysEx and other messages when a device connects, and
  text on its displays.
- Two devices of the same model, and lights of commands that have a state, such as playback.

## Tests

`tests/controllersurfaces_tests.cpp` covers what `controllerSurface.define` checks and fills in, the user's settings
across runs and changed scripts, the modes and ranges, every message and relative mode, pages, commands, failures and
the focused track, the ports with their detection, input and feedback on dummy MIDI ports, and scripts: several in the
folder, a failing one, the sandbox and a reload. `tests/studiosetup_tests.cpp` checks that the app runs a surface's UI
command.
