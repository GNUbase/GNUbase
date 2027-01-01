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
- **Events.** `controllerSurface.changed` with the surface, or null for any; `controllerSurface.touched` with the
  control that moved last (Last Touched Control, p. 1017); `controllerSurface.failed` when a mapped command fails;
  `controllerSurface.uiCommand` for the app; and `controllerSurface.reload` for what runs the scripts.

## The MIDI Remote tab

The project window's lower zone has a MIDI Remote tab, `ui::MidiRemotePanel` in `src/ui/midiremotepanel.cpp` (reference
manual pp. 1014-1018, `resources/styles/midiremote.rcss`). It follows `controllerSurface.list` and the
`controllerSurface.*` events:

- **The surface.** The selected controller's controls are drawn at the places that their `x`, `y`, `width` and
  `height` give them, or in a grid when the script gives none, each with its name and the function that the active
  mapping page maps to it. The places can be in any unit: zoom 1 shows the whole surface in the tab, which is also how a
  controller first shows, and the zoom limits are relative to that. The surface is fitted to the tab again whenever its
  size changes, such as when the lower zone's splitter moves. A control that moved is marked, and so is the one under
  the mouse. Small controls stay within their places, so the gap and the 12 dp minimum size don't make them overlap. A
  mapping with a parameter target shows the channel and the parameter's name, a command the first sentence of the command's
  description and a page its number or Next Page and Previous Page.
- **The controllers overview** lists every surface with whether its input is connected. Clicking one shows its
  surface; Previous and Next cycle through them. The indicator between them lights while another controller sends MIDI
  data and goes out shortly after its last movement. Add MIDI Controller Surface opens the dialog that adds a surface
  for a controller without a script (pp. 1020, 1024-1026): `resources/ui/add-midi-controller-surface.rml` takes the
  vendor, model and script creator (special characters aren't allowed) and the MIDI input and output ports, imports a
  script instead, and `controllerSurface.create` writes the surface as a script into the controllers folder.
- **The info line** has the overview button, the controllers, Edit MIDI Controller Surface (for a surface made by the
  surface editor), Undo and Redo and Go to MIDI Controller Surface while the surface editor is open, the mapping page's
  Previous and Next buttons and its selector, Open MIDI Remote Mapping Assistant, Zoom In, Zoom Out and Fit (also with G and H while the tab has the
  keyboard focus), the Last Touched Control and Last Hovered Control fields, Reload Scripts, Open Script Folder, Show
  Surface Element Rectangles and Open in Separate Window. A right click on the info line shows or hides its elements
  through its sections and context menu, as on the other info lines. Last Touched Control follows the surface's
  `touched` control and Last Hovered Control the control that the mouse last entered; both show the control and mapped
  function in one element and, for a mapped parameter over a channel, its value from `parameter.get` in another that
  stays visible. Show Surface Element Rectangles adds each control's place to its tile.
- **Mapping from the surface.** A double click on a control opens the mapping assistant with that control chosen. A
  right click on a control with a mapping of the user's offers Remove Mapping (p. 1023), which sends
  `controllerSurface.unmap`; the script's own mapping applies again.
- **Scripting tools.** Reload Scripts sends `controllerSurface.reload`; Open Script Folder opens the folder that
  `controllerSurface.list` names with the OS; Open in Separate Window floats the panel as any docking panel does.
- **Reads.** The panel reads `controllerSurface.list` and the project only while the tab shows, and takes up what it
  skipped when it shows again. A step that changed only channels or a bus's volume leaves its channels and parameters as
  they were (`changedOnly`, [edit-history.md](edit-history.md)), so each step of a fader drag reads no project; a
  channel that gets another instrument asks for its parameter names again, and a hosted instrument that reports its
  parameters later asks again too.

## The MIDI Remote Mapping Assistant

The mapping assistant (reference manual pp. 1022, 1033-1038) maps the controls of a surface to functions, in a window of
its own: `ui::MappingAssistant` in `src/ui/mappingassistant.cpp` on `resources/ui/mapping-assistant.rml`. The UI command
`window.mappingAssistant` opens it or brings it to the front, and so do the MIDI Remote tab's info line, in the surface
editor too, a double click on a control there and the project window toolbar's MIDI Remote Mapping Assistant section,
which is hidden by default. It shows the surface that the tab shows. The picture of the surface and the texts of the
mappings come from `src/ui/surfaceview.cpp`, which the tab uses too.

- **Choosing a control.** The control that moves on the device (`controllerSurface.touched`), unless Bypass MIDI
  Controller Learn Mode is on, or a click on the surface.
- **Choosing a function.** The parameter that is moved anywhere, in a view, a plug-in's window or by another client
  (`automation.touched`), unless Bypass Function Learn Mode is on; Pick for MIDI Remote Mapping in a parameter's context
  menu (where Assign to Modulator is, and in the instrument panels), which sends `controllerSurface.pick` with the track
  and the parameter's target and opens the assistant through the event `controllerSurface.picked`; or a click in the
  functions browser. A MIDI control that moves its own parameter chooses only itself: `automation.touched`
  has `held` false for it. A bus's and a MIDI track's volume and pan can't be
  mapped, so moving them chooses nothing.
- **Applying.** Apply Mapping, a double click on a control while a function is chosen, or on a function while a control
  is chosen sends `controllerSurface.map` for the active page. Then both are free for the next mapping. Reset Mapping
  forgets what is chosen.
- **The functions browser** has the parameters of the selected track (mappings that follow the track selection), the
  mixer's channels with their parameters, every command that a key can run by area as the key commands dialog names
  them, and the mapping pages with Next and Previous Page. The parameters of a channel are read when it is opened or
  the search needs them. Search finds functions by their name, their description or a category around them, at most 300.
- **Mappings.** The list shows the active page's mappings by control, function, type (parameter, key command or action)
  and whether the script (Factory) or the user made them; a click on a column's header sorts by it, a second one the
  other way round. The configuration of the selected one has the Value Mode, the Focus Mode (Fixed keeps the track that
  is selected at that moment, Track Selection follows it), the minimum and maximum in percent with Invert Minimum and
  Maximum, and Remove Selected Mapping. Changing a mapping of the script makes a mapping of the user's over it, which
  can be removed again. While a value is dragged, its newest step goes out once the engine has taken the one before.
- **Mapping pages.** The selector switches the active page, and Add Mapping Page and the settings menu's Delete, Rename
  and Duplicate change the pages; `mapping-page.rml` asks for a name. A new page becomes the active one. The script's
  pages can only be duplicated.

## The MIDI Controller Surface Editor

A surface that was made with Add MIDI Controller Surface is edited in the lower zone's MIDI Remote tab (reference manual
pp. 1020, 1024-1032). Such a surface is a Lua script in the controllers folder, made with `editor: true` in its
definition; `controllerSurface.create` writes it and every edit writes it again, so it stays when GNUbase starts again.
The engine refuses to change the controls of a surface that a script defined without the editor.

- **Commands.** `controllerSurface.addControl` adds a control, or several in one undo step, with its name, type, place,
  transmit, shape, first and last key and message; `controllerSurface.updateControl` changes its place, message,
  transmit, shape or key range; `controllerSurface.removeControl` takes it out, and the user's mapping of it waits for
  it to come back. Undo and redo (`controllerSurface.undo`, `controllerSurface.redo`) take the definition a step back or
  forward. The surface says `editor`, `canUndo`, `canRedo` and `learn`, the control that waits for a MIDI message, or
  null. `controllerSurface.create`, `remove` and `deleteScript` keep the scripts list up to date without running the
  scripts again. When a reload defines an editor surface with the same definition, its undo, redo and learn stay; a
  surface that was edited since the scripts began to run keeps the engine's definition.
- **MIDI Learn.** `controllerSurface.learn` with a control waits for the next channel message on the surface's input: a
  note, control change, poly pressure, channel pressure or pitch bend gives the control its status, channel and number,
  its message range absolute from the message's type (pitch bend 14 bits wide). With `type` (and `x`, `y`, `width`,
  `height`) the message adds a control; controls that are only drawn, piano keys and blind panels, learn nothing.
  Without a control, learning ends; a second click on MIDI Learn or MIDI Monitor cancels it, and so do closing the
  editor, choosing another control or surface and opening the overview. The message also comes through
  `controllerSurface.remoteInput` with the surface, so a client or a test can move it.
- **Placement Mode and Edit Mode.** The editor has the message board, the control types (pp. 1029-1030), the surface
  display on its fixed grid and the properties of the selected control. In Placement Mode a click on a cell places the
  cursor, the arrow keys move it and Shift+arrows resize it; Add to Surface adds the chosen type there, where an X/Y
  pad, an X/Y joystick and a push encoder are two controls in one undo step, and MIDI Learn arms the next message to add
  one. Clicking a control enters Edit Mode: the arrow keys move it, Shift+arrows resize it, and the properties change
  its place, its message with channel (shown from 1 to 16), number, resolution and value mode, its range, Transmit to
  Hardware, its shape (lamps and blind panels) and its key range (piano keys). A text field applies its value on Enter
  or when it loses the focus, and only if it changed; a field left without a change shows its real value again and the
  other fields stay as they are, so the focus moves on to the next one. One edit is one undo step. Choosing a 14-bit
  message sets the range to its full width. The grid is a repeating background in the theme, without an element per
  cell, and a click's cell comes from the mouse position, so a control at a place of 1000 by 1000 costs no more elements
  than one at the start. MIDI Monitor learns the selected control's message. Remove from Surface removes it. Escape or
  Go to MIDI Controller Surface closes the editor, and Undo and Redo on the info line step through the edits.
- **Removing a surface and managing scripts.** `controllerSurface.remove` removes a disconnected surface with its saved
  settings; the script of a surface made by the editor goes too (Remove Controller Surface, pp. 1032, 1043).
  `controllerSurface.importScript` copies a `.lua` script into the controllers folder and announces
  `controllerSurface.reload`; `controllerSurface.exportScript` writes a script to a file;
  `controllerSurface.deleteScript` removes a script with its surfaces and their saved settings (pp. 1021, 1045-1046).
  The scripts list follows a created or removed script at once, without running the scripts.

## Not yet

- The MIDI Remote Manager: the controllers and scripts with their details, removing a surface and its saved settings,
  disabling, deleting, exporting and importing scripts, editing a surface from it, and Studio > MIDI Remote Manager (pp.
  1041-1046), as well as the info line's button for it.
- In the mapping assistant: learning a command by using it, the scope of a mapping (Project scope, below), layer zones,
  and mute and solo buttons in the mixer with Pick for MIDI Remote Mapping; moving them chooses mute as a function, and
  solo is no parameter.
- The MIDI Remote script console with a script's log and the ports in use (p. 1047), and the programmer's guide, as
  well as Open Setup Information on a surface.
- In the surface editor: dragging controls and resize handles, Create Label Field, choosing several controls at once,
  and MIDI Learn in Placement Mode for the types that add two controls. The surface display doesn't yet draw the key
  range of piano keys, and the vendor is a text field rather than the pop-up menu with Add Vendor (p. 1025).
- The Quick Control Focus group with its focus setup and lock (pp. 1017, 1039-1041), and banks of channels that a
  button moves on.
- Mappings that are saved with the project (Project scope, p. 1038).
- Import and export of a script with its mappings and setup information (pp. 1021, 1045) beyond the script file
  itself, moving a deleted script to the OS trash (Delete Script removes it), and scripts that come with GNUbase.
- Scripts that go on running: handlers for a control's movements, SysEx and other messages when a device connects, and
  text on its displays.
- Two devices of the same model, and lights of commands that have a state, such as playback.

## Tests

`tests/controllersurfaces_tests.cpp` covers what `controllerSurface.define` checks and fills in, the user's settings
  across runs and changed scripts, the modes and ranges, every message and relative mode, pages, commands, failures and
  the focused track, the ports with their detection, input and feedback on dummy MIDI ports, scripts: several in the
  folder, a failing one, the sandbox and a reload, and the surface editor's commands: creating a surface and its script,
  adding one or several controls in one undo step, changing and removing controls, shape and key range, undo and redo,
  MIDI Learn and learning a new control, a reload that keeps the history and learn of the same definition and keeps an
  edit made while the scripts run, an edit whose script can't be saved changing nothing, a written script that runs
  again with the same controls, messages, places and pages, removing a surface with its settings and script, and
  importing, exporting and deleting scripts. `tests/studiosetup_tests.cpp` checks that the app runs a surface's UI
  command. `tests/midiremote_ui_tests.cpp` covers the MIDI Remote tab: the surface's controls and mappings in any unit,
  the info line's controller and page selection, the overview and its incoming indicator, the last touched and hovered
  controls and their value, the info line's sections and context menu, zoom and Fit, a mapping to an inserted plug-in's
  parameter that keeps its name while channel parameters change, a mapping that shows a channel's new instrument's
  parameter and asks for the parameter names again when a hosted instrument reports them, what the tab takes up after
  being hidden, the surface following the lower zone's splitter, the scripting tools, opening it in a separate window,
  the surface editor (placement and edit mode, arrow keys that keep their places until the list answers, properties
  typed one character at a time and one undo step, the focus moving from one property field to the next, shape, 14-bit
  range and channel from 1, MIDI Learn and its cancelling, two-control types in one undo step, a grid without cell
  elements at 1000 by 1000, and undo), the Add MIDI Controller Surface dialog with its import errors and closing on
  success, and that they have no untranslated text in pseudo mode. `tests/mixerwindow_tests.cpp` checks that a fader
  drag with the MIDI Remote tab open reads the project at most once. `tests/mappingassistant_ui_tests.cpp` covers the
  mapping assistant: choosing by touching a control and moving a parameter, also when the control moves its own, both
  bypasses, Pick for MIDI Remote Mapping, the functions browser with its search and double clicks, a channel's new
  instrument and MIDI effects, the zoom, sorting, configuring and removing mappings, the mapping pages, opening it from
  the tab and the toolbar, no surface, the texts of commands and pseudo mode.
