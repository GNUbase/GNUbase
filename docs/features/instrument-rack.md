# Instrument rack and instruments window

The instrument rack (#118, reference manual pp. 93–94, 985–987) lists track instruments and standalone rack returns.
Both use the engine's existing instrument processing and MIDI routing.

## Opening the rack

`window.instrumentRack` opens the Instruments tab in the project window's right zone. Studio > Instruments
(`window.instruments`) opens that panel in a separate window. Both show the same rack, and the window's Dock button
returns it to the right zone. The docking system keeps its layout and handles live reload as for other panels.

The rack shows a Track section followed by a Rack section in both windows (reference manual p. 94). Track instruments
belong to Track and standalone returns belong to Rack, each in project track order. Each entry shows its track's name
and the loaded instrument's name from `processor.list`. An unloaded return stays in the rack as No Instrument, with Edit
disabled; unloaded regular instrument tracks have no entry. Select Instrument opens the instrument selector for that
slot, which changes or unloads its instrument through `channel.set`.
The rack follows changes from every engine client, including renaming tracks, changing their instruments, removing
tracks, undo, redo and replacing the project.

Find Instruments in the toolbar lists loaded instruments in Track-then-Rack order, with their kind and track name.
Unloaded returns are omitted, and the selector is disabled without a loaded instrument. Choosing one scrolls it into
view while keeping keyboard focus in the selector, so arrow keys can continue finding entries. Renames update the
choices; unloading or removing the chosen instrument or replacing the project clears the choice. This navigation is
local to each rack window and adds no undo step.

Show All Track QCs expands every slot's existing track quick controls; with all expanded it becomes Hide All Track QCs.
When only some sections are open, Show All opens the others. Both actions keep the toolbar button alive while changing
the sections, use the existing small quick-control queries and add no project reads or history steps. The control is
disabled in an empty rack. These remain track assignments; each loaded instrument also has its own global (VST)
quick controls below.

Double-click an entry's name to rename its instrument track or return (reference manual p. 987). Enter or leaving the
field commits through `track.set` in one undo step; Escape cancels. Renaming updates the track list, MIDI routing names
and an open control panel through the existing track events.

Channel level, send, routing and other control changes and bus-volume steps do not change its entries, so they trigger
no project read, even while the rack is hidden. `ChannelSteps` settles each step's `channel.changed` events at
`history.changed`; `takeChannel` updates the cached channels and a read follows only if an instrument, its activation or
its A/B selection changed, or a channel is not cached yet. Other steps still refresh the rack; `project.reset` clears
the cached project before the next one is read, so reused channel ids cannot keep the previous project's instruments.

Track Quick Controls on each slot expands eight existing track quick-control assignments, initially collapsed to keep
compact rack windows usable. Assign parameters with the inspector or `quickControl.assign`; the rack reads them through
`quickControl.list` and edits assigned values with `parameter.set` on the slot's channel. Unassigned or unavailable
parameters show No Parameter. Continuous values use a value field and parameters with named options use a selector. A
wheel or drag gesture is one undo step. Value replies update controls in place, keeping a gesture ahead of earlier
replies. Channel-only steps query expanded slots without reading the full project. Closing the section stops these
queries. These are track assignments, shared with the inspector, rather than a separate bank of global instrument quick
controls.

Each loaded instrument also has its own up to 8 global (VST) quick controls (reference manual pp. 985–986,
1089–1090), which the user doesn't assign: `quickControl.globalList` lists the instrument's defaults. A focus button
(`.instrument-global-focus`), a Show/Hide global quick controls button (`.instrument-global-toggle`) and up to 8 rows
(`.instrument-global-controls`) show the parameter's name, or No Parameter for an empty slot, and a value field or
options list; a value gesture sends `parameter.set` with the slot's target in one undo step, and the rows update in
place when the engine answers. The toolbar has Show All/Hide All global quick controls (`#instrument-global-all`),
previous and next focus buttons (`#instrument-focus-prev`, `#instrument-focus-next`) wrapping among loaded instruments,
and Settings (`#instrument-global-settings`, menu `#instrument-global-settings-menu`) with Show global quick controls
for One Slot Only (`#instrument-global-one`) and Remote-Control Focus for global quick controls follows track selection
(`#instrument-focus-follow`). The focus follows a selected instrument track or rack return, or the instrument a selected
MIDI track plays into, and is sent to the engine as `quickControl.globalRemoteFocus` so that the global (VST) quick
controls' remote control drives it. The modes and expansions are local to each rack window, and neither they nor the
focus add an undo step. Unloaded returns have no global quick controls. The slots follow the instrument a track plays,
and channel-only steps refresh their values without a project read.

## Instrument selector

`ui::InstrumentChoices` (`src/ui/instrumentchoices.h`) gives the inspector's, the track list's and the rack's instrument
selector the same offered instruments and their programs.

The instrument selector (reference manual p. 984) lists No Instrument, then the offered instruments of the plugin
manager's active instrument collection ([plugin-manager.md](plugin-manager.md)) that `processor.list` and `plugins.get`
name, in the collection's order, with its folders as headers and its separators; the loaded one is checked. Built-in
instruments come from `processor.list`; third-party instruments come from `plugins.get` and must be instruments that
are not hidden or blocklisted. The external instruments this computer has set up follow them, tagged External
([external-hardware.md](external-hardware.md), p. 49), and the selector reads them again when they change. A track whose
instrument isn't set up any more shows its name without the prefix, in the rack's entry and in the panel's title. The
search field keeps the instruments whose name, category or features (from `plugins.get`) have the text, in any case,
and the headers with a kept instrument under them; the collection's separators show only without a search. Plug-in
Collections and Options lists the instrument collections and activates the one chosen (`plugins.collectionActivate`);
for the Default collection, Sort By Category and Sort By Vendor group its instruments under a header per category or
vendor, and choosing the checked one again turns sorting off. Sorting is local to each rack window. The selector
follows `plugins.changed`, also while it is closed; while it is open, its
search field keeps the focus and the text (`ui::fillSearchMenu`, as in the insert rack's effect selector). The tree's
Expand and Collapse are left out: its folders and groups are flat headers, and a folder without an offered instrument has
none. A separator marks the end of a folder before an instrument that follows it, and separators show only between two
things to list. The insert effect selector shares the code for a collection's entries and the search
(`src/ui/collectionmenu.h`).

## Adding tracks

Add Track Instrument opens the existing add-track dialog on its Instrument page, in the rack's window. Its choices,
Count, placement and undo behavior are those of [the add-track dialog](add-track.md).

Add MIDI Track on an entry adds a MIDI track with that instrument track's name and its channel as the output, through
one `track.add`, and selects it. Undo removes that MIDI track in one step. The rack shows the engine's error if the
track cannot be added, for example if another client removed the instrument while the rack was still showing it.

## Input options and freeze

Input Options on a slot lists the source tracks with a direct MIDI output or an enabled MIDI send to that instrument
(reference manual p. 987). Bypassed sends and routes to other instruments are omitted, and a source appears once even
when several routes reach the instrument. Select chooses that source in the project track list. Mute and Solo toggle the
source channel's existing flags through `channel.set`, each in one undo step; they operate on the source track, rather
than muting only this destination. The menu shows their checked states and follows external changes, renames, routing
changes and removal. Without sources it shows No MIDI inputs routed. The instrument track's internal MIDI source is
managed through its own track controls; it is not a separate incoming route in this menu.

For a hosted instrument with more than one output, the menu lists the further ones under Activate Outputs (p. 987),
checked while they are active; choosing one sends `instrument.setOutputActive`, which adds or removes the return that
plays it ([plugin-slots.md](plugin-slots.md#outputs-of-a-hosted-instrument-73)). Such a return is a track and a mixer
channel, but no entry of the rack, and the lists of MIDI outputs leave it out.

The input menu reads the rack's cached project. Channel-only steps update that cache and its menu without another full
project read. Each rack window owns its menu and removes its event listeners and document elements when it closes.

## MIDI activity

The light in each slot's Input Options button and the Event Received Indicator in the instrument panel's toolbar light
up while the instrument receives MIDI (reference manual pp. 982, 987): for 100 ms of audio after each note-on or
controller that reaches it, from its own track's input and parts or from the MIDI tracks and sends routed to a
standalone return. Note-offs and other messages don't light them. The engine measures this per instrument channel on
the audio thread: the channel strip whose source is the instrument (`ChannelStrip::playsInstrument`) looks at what
its `InstrumentChannel` played in the block and publishes through an atomic in the channel's `ChannelState`, without
allocating or locking, as the level meters do. `meter.get` returns it as each channel's `midiActivity`, a MIDI track's
own being the notes and controllers it plays, and `Engine::readMeters` in the meter frame's `midi`, which the UI reads
once a frame.

`ui::MidiActivityLights` sets `.lit` on the lights through the UI's one meter reader while a rack or a panel is open;
the panels' lights stop reading the meters when the last panel closes. The lights use the themed event received
indicator the sampler's panel uses too (`.event-indicator`).

## Plug-in windows

Window > Hide Plug-in Windows (`window.hidePluginWindows`, reference manual pp. 566, 983) minimizes every open
instrument panel, the plug-in windows of GNUbase's built-in instruments, and hides every open hosted plug-in editor
through `plugin.setEditorShown`; it is checked while they are hidden, and choosing it again (Show Plug-in Windows)
restores the panels and shows the editors. Close All Plug-in Windows (`window.closePluginWindows`, p. 984) closes them
all, closing the editors through `plugin.closeEditor`. Both are disabled while no panel or editor is open, and hiding
ends when the last one closes. A panel or editor opened while the others are hidden opens normally. They are UI
commands, which the MCP UI tools reach (`ui.command`).

Freeze on a track-instrument or standalone-return slot opens the existing Freeze Channel Options dialog in that rack's
window (reference manual pp. 991–993). It targets that instrument independently of the project track-list selection.
Tail Size, Include Inserts for Instrument Tracks, asynchronous progress/cancellation and the completed job's undo step
use the existing [freeze workflow](render-in-place.md). The button is checked while the engine state is frozen; clicking
it then opens Unfreeze Channel Options, including Keep/Delete Freeze Files. Cancel changes nothing, and external freeze,
unfreeze and undo update the button. An unloaded, unfrozen return disables Freeze.

A return's freeze includes the notes routed through separate MIDI tracks' outputs and enabled MIDI sends, including
their release tail. During the job those sources are protected by the existing render locks; cancellation removes its
partial files without changing the document or history. The return then plays its freeze file instead of its instrument.
With Include Inserts off, its pre section and inserts keep playing on the file, with their automation; with it on, those
are rendered into the file. Fader, pan, EQ and sends remain live. Freeze turns off monitor and record enable on MIDI
tracks routed directly to the return, as it does for track instruments. Native project saves preserve the return type
and freeze file. Unfreezing and undo/redo restore the corresponding audio path. Render in place remains limited to audio
and regular instrument tracks.

## Instrument control panels

Edit Instrument opens a hosted instrument's own editor for an instrument track or return whose instrument is a
third-party plug-in, like the Inserts rack's edit button, and shows it again when Window > Hide Plug-in Windows hid it;
if the plug-in has no editor or can't open it, and for a built-in track instrument or return, it opens a separate
generic control panel (reference manual pp. 982–988). Right-click Edit Instrument on a hosted rack entry and choose
Switch to Generic Editor to open that panel directly. Opening it again raises the same window. Each panel shows the
track and instrument names and editable parameters from `parameter.list`. Built-in instruments with factory programs
also show their program selector. Parameter edits share the engine's undo history. Successive wheel or drag changes in
one gesture form one undo step. On continuous hosted parameters, the wheel and arrow keys move one hundredth of the
range per step. Programs, presets and parameter changes update the displayed controls. A hosted panel that opens while a
plug-in is loading fills in its controls when the engine reports the parameters. It follows numeric changes from the
channel and the plug-in, and refreshes the list when parameter metadata, the instrument, its preset or its bank changes.
If an engine query delivers another refresh while one is already running, the panel keeps the newer controls and
continues to use the loaded instrument's A/B commands.

Active in a rack slot or its panel activates or deactivates the loaded instrument's live source (reference manual pp.
982, 987). Deactivation removes the source processor from the live graph, while keeping the instrument, its parameters,
MIDI routing and both parameter banks in the document. Reactivation restores the source with the current settings. The
channel's audio inserts and frozen playback keep their existing behavior. Unloaded slots disable Active and A/B.

Loading a different nonempty instrument through `channel.set` activates the new source, including loading into an
unloaded return. The new instrument already starts with default parameters and bank A; activating it also makes it ready
to audition. Reselecting the same instrument, changing its parameters or loading a program preserves an intentional
deactivation. Unloading preserves the flag until another instrument is loaded. Replacement and its activation are one
undo step, so undo restores the old instrument, its banks and its previous activation. Failed replacements change none
of them. This resolves the non-blocking activation note from the review of #2382.

Each rack slot also offers its built-in factory programs (reference manual p. 989), using `processor.list` and
`instrument.loadProgram`, as the generic panel does. The panel's previous and next buttons beside its program selector
load the program before or after the one shown, wrapping around; from No Program they load the last or the first one
(reference manual p. 983). Each load is one undo step, and the buttons are disabled without factory programs. The selector shows the program whose values match all current
static parameters, including defaults for parameters the program omits; edited values show No Program. Selecting that
placeholder changes nothing. Programs apply to the selected A/B bank in one undo step and keep an inactive instrument
inactive. The rack and open panel follow program loads, parameter edits and undo from other clients. Instruments without
factory programs disable the selector, except for external instruments: theirs has the values `off` and `program:bank`,
Off and the patches of the instrument's MIDI device, and sends `channel.set` `program` and `bank`; it is disabled without
an installed device ([external-hardware.md](external-hardware.md)). User sound presets are separate from these factory
programs.

A/B in either view switches between two parameter settings. B starts as a copy of A on the first switch. Parameter edits
and factory programs affect the selected bank; switching restores the other bank's parameter values. Functions > Apply
Current Settings to A and B copies the current parameters to the other bank without switching. Banks contain parameter
values; sample references, drum pads, routing and automation are shared. Each operation is one undo step, and the panel
and rack follow changes from other clients.

The engine commands are `instrument.setActive` (`channel`, `active`), `instrument.switchSettings` (`channel`) and
`instrument.copySettingsToOther` (`channel`) for built-in instruments. Each returns the changed `channel` and emits
`channel.changed`. For hosted instruments, the rack and generic panel use `plugin.compare` and `plugin.applyCompare`
with the instrument's channel as the slot. These background jobs save and restore the plug-in state and parameter
values. Each completion reports the channel and updates the bank shown in both views. Native project data saves
`instrumentActive`, `settingsB`, `otherParameters` and hosted instruments' `otherInstrumentState`. Projects without the
activation flag load as active, and instruments without bank data use A.

Read toggles reading the instrument's existing automation lanes in one undo step, leaves other automation targets and
write flags unchanged and follows lane changes from other clients. The button shows its enabled state when all
instrument lanes have Read enabled; with no lanes it is off.

Write only toggles the `write` flags of existing instrument lanes through `automationLane.set`, grouped in one
`history.transaction`. It shows enabled if any of those lanes have Write on, is disabled when there are none, and leaves
Read and other automation targets unchanged. Neither button creates lanes. The current engine already records
`parameter.set` edits into existing write-enabled instrument lanes while playback runs. This slice changes no automation
engine or write-mode state.

The panel's Functions menu, also available by right-clicking its background, offers Copy Parameter Settings and Paste
Parameter Settings (reference manual p. 988). Copy captures the current static instrument parameter values through
`parameter.list` in an application clipboard. Paste is available only for instances of the same built-in instrument and
sends its `parameter.set` commands in one undoable transaction; subsequent source edits do not change the copied values.
It copies parameter values only, leaving samples, drum-pad assignments, routing and automation lanes alone. The
clipboard lasts for the application session and can be used after the source panel closes.

A right click on a built-in or hosted parameter in the generic panel opens `#instrument-parameter-menu` with Add "x" to
Quick Controls and Add "x" to Quick Controls Slot (reference manual p. 1009). They send `quickControl.assign` with the
parameter's instrument target to the first empty slot or the slot chosen, as [quick-controls.md](quick-controls.md)
describes. Elsewhere the right click opens the Functions menu.

Panels follow track renames and instrument replacements, and close when their track or instrument is removed or the
project is replaced. Each panel reads the project once when opened, then follows channel, track and automation events.
Channel level changes update its cached channel without reading the full project. Closing a panel removes its event
subscriptions, and different instruments have independent windows and controls.

## User sound presets

Presets on a rack slot or in its generic panel opens Instrument Sound Presets in that window (reference manual pp.
988–990). The panel Functions/context menu also offers Load Preset and Save Preset, which open the same browser. The
browser lists the user's compatible presets by name, filters Results by a search text and the category and style
attributes, and lists favorites first. Save as stores the current sound under the entered name, replacing that name;
Load applies the selected sound and keeps the browser open, and Close closes it without changing the sound. Revert to
Last Setting loads again the preset that was current when the browser opened and selects it in the Results list; it
stays disabled when no preset is current, as for the built-in instruments, whose presets report none. Saving adds no
undo step; loading is one undo step. Show Attribute Inspector shows the attributes the preset is saved with (reference
manual pp. 795, 989): Category, Sub Category, Style, Sub Style, Character, Author and Comment, as text. Missing sample
files are named after saving. An unloaded slot disables Presets. Removing the target or replacing its
instrument/project closes the browser. The docked rack, floating rack and panel share the same library. For a hosted
instrument the presets are the plugin's, the Favorite button marks or unmarks the chosen preset with
`plugin.setPresetFavorite`, and Revert follows a renamed or removed preset.

`instrument.savePreset` takes `channel`, `name` and optional `attributes`, an object with any of `category`,
`subCategory`, `style`, `subStyle`, `character`, `author` and `comment` as text; empty ones are left out, and saving
replaces those the name had. They are kept by preset name in `Preset Attributes.json` next to the presets, which
renaming follows and removing clears, and `instrument.presets` returns them as each preset's `attributes`. It stores
the current instrument parameter values, a sampler's sample and drum pads with their names, settings and samples as
`Instrument Presets/<name>.dawproject` in the settings folder. Sample media is embedded through the same file and
clip-copying helpers as track presets. Missing media remains referenced and is returned in `missing`; the result also
names `file`. The preset contains the current sound, independently of whether its source is a regular instrument track
or a standalone return.

`instrument.presets` lists readable presets with `name`, `file` and `instrument`, sorted by file name. Optional
`channel` limits it to that loaded instrument and returns its `track` and `instrument`; without it these are 0 and
empty. Unreadable files are skipped, and `readOnly` is true without a settings folder. Saving announces
`instrument.presetsChanged` with `name`, which refreshes an open browser. The browser uses these small queries and
introduces no full project reads on level-only steps.

The browser also manages the library (Preset Management, reference manual p. 983). Rename gives the selected preset the
name entered under Save as, Remove deletes it, and Default makes it its instrument's default preset or, when it already
is, clears that (Default Preset, p. 988); the panel's Functions/context menu offers Default Preset, which opens the same
browser. None of these touch the project or its history. `instrument.renamePreset` (`name`, `newName`) refuses a name
another preset has; `instrument.removePreset` (`name`) deletes the file. `instrument.setDefaultPreset` (`instrument`,
`name`, empty to clear) accepts only a preset of that instrument. The defaults are kept per instrument in `Default
Presets.json` next to the presets; renaming keeps a default and removing clears it. Each announces
`instrument.presetsChanged`, and `instrument.presets` marks the default preset with `default`.

`track.add`, `instrument.createRack` and `channel.set` load the default preset's sound into every channel that a
different built-in instrument was loaded into, in the command's own undo step, as `instrument.loadPreset` would, also
inside `history.transaction`; their results show the channel with that sound. The engine runs this through
`ProjectModel::setInstrumentLoaded` after those commands, but not when another command runs them through `runEdit`, so
`sampler.create` and `drum.create` keep the sound they bring, as do reselecting the loaded instrument, track presets
and duplicates. A missing or unreadable
default preset leaves the instrument at its defaults.

`instrument.loadPreset` takes `channel` and `name` and requires the same loaded built-in instrument. It applies the
parameter values to the current A/B bank and imports the sample and pads, reusing matching pool clips and media. Sample
and pad assignments are shared between the banks, as in the existing model. Track names, channel settings and inserts,
routing, activation, automation, quick-control assignments and the other bank's parameters stay as they are. Native
project and undo state keep the imported sound. Instrument presets differ from track presets, which also contain channel
and track settings.

## Standalone instruments in the engine

Right-click an empty area of the docked or floating rack and choose Add Rack Instrument to open the instrument and name
dialog in that window (reference manual p. 981). The toolbar button is retained as an additional shortcut. Create MIDI
Track starts checked. Create calls `instrument.createRack`, then opens the instrument panel. Cancel adds nothing. The
dialog's instruments are the offered built-in and third-party instruments from `processor.list` and `plugins.get`,
sorted by name.

`instrument.createRack` takes `instrument` (a built-in instrument or a plugin instrument id the selectors offer, as
`channel.set` takes), optional `name` (default the instrument's name), optional audio `output` and `midiTrack` (default
true). It reuses the first top-level folder named Rack Instruments, or creates one, and adds a
named instance folder with the return inside it. The return owns both its instrument and synth-channel automation lanes
in the existing model. The optional MIDI source is a separate top-level track, named after and routed to the return. All
additions are one undo step; failure leaves the project unchanged. The result has `track`, `channel`, the instance
`folder` id and `midiTrack` id (0 when omitted). The usual track events announce the additions. Folder organisation
persists in the native project data. Additional MIDI tracks can use the rack's Add MIDI Track button or choose the
return in the shared MIDI output lists and add-track dialog.

`track.add` with `type: "rackInstrument"` creates a standalone built-in instrument return (reference manual p. 981). Its
channel owns the instrument, parameters, audio routing and automation; separate MIDI tracks send notes to that channel
with `output`. The return is an automation owner in the track tree, rather than a MIDI recording track: it has no MIDI
parts, monitor or record-enable control. Creating it adds no MIDI track automatically. `instrument` selects a built-in
instrument from `processor.list`, or is empty for an unloaded return. The usual name, folder, format and output
arguments apply. The result and events are the existing `track.add` result and `track.added` event, with the distinct
`rackInstrument` type; MCP and Lua use the same commands and schemas.

Several MIDI tracks can share a return. Its channel accepts `parameter.*`, `instrument.loadProgram`, channel controls
and instrument automation lanes as an instrument track's does. Read-enabled parameter automation plays through the same
audio path. `track.remove` removes the return and disconnects MIDI tracks routed to it, keeping their parts; undo
restores the return, its settings and the routing together. The return's channel is classified as an instrument in mixer
views.

Instrument-parameter automation can be copied to another range on the same return or to another return with the same
instrument. Returns have no media type in project rules, like folders and ruler tracks, so Audio filters leave them
unchanged.

The native project entry preserves the return type, instrument, static parameters, automation and MIDI routing. The
DAWproject XML describes an instrument channel with note content for interoperability; the distinct return type and
built-in instrument remain native data, as built-in instruments already do.

## Hosted instrument parameters and state

A hosted instrument's parameters are listed by `parameter.list` under `instrument` targets and changed by
`parameter.set` in the channel's `instrumentParameters`, in one undo step; `plugin.parameters` reports them with the
channel's id as the instrument slot's id. The channel's `instrumentState` is the plugin's own state blob, loaded into
the plugin before the values set. The native project entry saves it as base64, and a DAWproject file writes it as the
instrument device's state file under `plugins/`; a file without GNUbase's entry reads the id and state from the device.
Automation lanes can target the reported parameters as `instrument` targets and play into the plugin. Loading another
instrument clears its state and values, and the hosted instrument's parameter changes survive undo, redo and a project
round trip ([plugin-slots.md](plugin-slots.md#instrument-slots-73)). A hosted instrument's presets are listed, stepped,
saved and loaded through the plugin preset commands with the channel's id as the slot, in GNUbase's `Plugin Presets`
folder and the plugin's format-native presets; loading one replaces the sound in one undo step named Load plugin preset.
The rack's and panel's preset browser opens for hosted instruments too: it lists the plugin's factory presets once
background discovery finishes and GNUbase user presets, saves the live state and attributes with `plugin.savePreset`,
loads a chosen preset with `plugin.loadPreset` on a background job, and follows `plugin.presetsChanged`. Rename, Remove
and Default work on user presets, with `plugin.renamePreset`, `plugin.removePreset`, `plugin.setDefaultPreset` and
`plugin.clearDefaultPreset`; they are disabled on the plugin's own presets. A hosted instrument that `track.add`,
`instrument.createRack` or `channel.set` loads starts with its plugin's default preset, in the command's own undo step.

## Remaining work

The engine now records parameter edits for existing write-enabled lanes. Enabling instrument Write without an existing
lane and creating lanes on first write remain. The automation engine, its write modes and the automation panel are
outside this slice; #122, #123 and #195 remain open with partial work merged.

Third-party instruments are offered in the instrument selector and the add track and Add Rack Instrument dialogs, and
the engine hosts plugin instruments in `channel.set`, `track.add` and `instrument.createRack` (#73), with their
parameters, state, presets and automation wired. Native editors and generic control panels for third-party instruments
are still to come, as are their A/B settings. A hosted instrument with side-chain inputs has Activate/Deactivate
Side-Chaining and Set up Side-Chain Routing in its control panel and the switch in its context menu (reference manual
pp. 987-988, 996-997), which open the Side-Chain Routing panel of
[plugin-slots.md](plugin-slots.md#side-chain-sources-74); built-in instruments expose one output and no side-chain
input. Global quick controls are the instrument's own and shown on each loaded instrument; MIDI Channel follows track
selection (p. 986) is not in the rack because it has no MIDI channel selector yet. Preset attributes are the instrument
presets' own; track presets don't have them yet, and nothing searches or filters by them before the media browser.

## Checks

`tests/instrumentrack_ui_tests.cpp` drives the real app through UI automation: track and instrument names (including
markup characters), unloaded instruments and unrelated tracks, changes from another client, undo, redo and project
replacement; a MIDI track routed to the chosen one of two instruments with undo and redo; and the floating rack's
Instrument page, adding a track there, docking it and opening the same page in the right zone. It also counts UI project
reads for level, pan, send and bus-volume steps with the rack visible and hidden, for routing, mute and record-enable
changes, and checks that an instrument replacement still refreshes the rack.

`tests/instrumentrack_ui_tests.cpp` (`the instrument panel sets a hosted instrument's side-chain and opens the routing
panel`) checks the side-chain switch, the routing panel button and the context menu item of a hosted instrument with
side-chain inputs, switching its side-chain and adding a source in the panel.

The panel tests cover opening an existing window again, grouped parameter edits and undo, external value and name
changes, independent programs and automation controls, instrument replacement, track removal, project replacement and
closing and reopening a panel. They check that the panel creates no automation lanes and that Read leaves other
automation targets and write flags unchanged, with undo restoring the Read state. An engine command hook counts project
reads from all clients while a panel is open and channel levels change, checking that none occur.

`tests/rackinstrument_tests.cpp` covers the standalone return's creation and restrictions, shared MIDI routing,
parameters and programs, undoable removal, native JSON and project-file round trips, unloading and reloading an
instrument, and audio output matching an instrument track fed by the same MIDI tracks. A render with instrument-level
automation at zero verifies that the return reads its parameter automation.

`tests/automation_tests.cpp` checks copying instrument automation onto the same return and a second one, including
copies from a regular instrument track and undo/redo. `tests/projectrules_tests.cpp` checks that an Audio filter finds
and deletes an audio track while leaving a standalone return intact.

The rack UI tests also create returns from both rack windows, check optional MIDI-source creation and automatic panel
opening, and exercise return listing, instrument unloading, undo, manager visibility changes and external changes. The
no-project-read test covers an open return panel as well as a regular instrument panel. The engine rack tests check
organised creation, root-folder reuse, the optional source, atomic failure, one-step undo/redo and persistence of the
created group.

The MIDI send inspector and mixer routing tests in `tests/inspector_tests.cpp` and `tests/mixerwindow_tests.cpp` run
with regular instrument tracks and standalone returns as destinations.

The rack section test interleaves track instruments and returns, including an unloaded return, and checks their section
membership and Track-before-Rack order in both windows. The context-menu test right-clicks an empty list in each window,
opens Add Rack Instrument from its menu and checks that cancelling leaves the project unchanged.

The additional panel tests cover copying a program's parameter values between a track instrument and a return, clipboard
isolation from later source edits, one-step paste undo/redo and incompatible instruments. Rename tests exercise both
instrument types in each rack window, including markup characters, panel-title updates, undo and Escape. Write tests
cover only existing lane flags, independent Read/other targets, undo/redo, external lane changes and no new lanes or
points while stopped.

The activation and A/B UI tests cover instrument tracks and returns in both rack windows at 1024×600 and 1024×684,
mutual panel/rack updates, independent banks, copying the current bank and undo. The engine rack tests check command
refusals, undo/redo, native JSON and project-file persistence, silent rendering while inactive and restoration of the
same audio after reactivation.

The rack quick-control tests cover eight slots, initially collapsed sections, continuous and option values, grouped
wheel edits, undo, external value changes and removed assignments on instrument tracks and returns in docked and
floating racks at both compact window sizes. They count project reads during gestures and external level-only changes.
The global quick-control tests cover the instrument's own slots, value edits through `parameter.set` in one undo step
without project reads, values following an external `parameter.set` and a changed instrument, Show All/Hide All,
per-instrument and Previous/Next focus with wrapping and the engine's `quickControl.globalRemoteFocus` following it,
Show global quick controls for One Slot Only, the focus following the track selection for an instrument track, a rack
return and a MIDI track routed to one, disabled controls on unloaded
returns, and pseudo-mode translation of the new toolbar, entry and settings menu text. The instrument panel's parameter
context menu adds Level and Attack to the next empty and a chosen quick control slot for an instrument track and a rack
return, one undo step each, opens the panel's Functions menu elsewhere, assigns nothing when all 8 slots are taken, and
its menu text is translated in pseudo mode. A pseudo-mode test also audits the whole panel, its Functions menu and the
sound preset browser with its messages and user data.

The replacement tests check both instrument types: a different loaded instrument reactivates, same-instrument and
program edits preserve deactivation, invalid replacements are atomic, undo/redo restore the old state and loading after
unloading activates. Compact-window UI tests cover replacement, factory program selection, bank-independent activation,
undo and external program/parameter changes. The toolbar tests use an overflowing mixed list at both compact sizes in
both windows: finding and scrolling to an entry, show/hide all quick controls, partially expanded sections, no new
project reads or history steps, renamed choices, removal and an empty replacement project.

The input-menu tests cover instrument tracks and returns in both rack windows at 1024×600 and 1024×684: direct routes,
enabled MIDI sends, bypassed sends, escaped names, source selection, mute and solo, one-step undo, cached checked
states, no added project reads for the channel controls, renamed sources, rerouting and removal. The rack freeze tests
use both instrument types, window layouts and sizes, verify the dialog opens in the rack's window, cancel without
changing history, freeze only the chosen instrument with inserts excluded, follow completion and checked state,
unfreeze, undo and the unloaded return's disabled control. Both sets drive the real app's automation API in Debug and
Release.

The return regressions in `tests/renderinplace_tests.cpp` compare frozen and live audio, with inserts rendered or left
live with their automation. They check saved-project restoration, MIDI output and send sources, the later send's release
tail, source monitor/record flags, render locks, cancellation cleanup, one-step completion and undo/redo. Return event
rendering remains outside this slice.

The sound-preset tests in `tests/instrumentpresets_tests.cpp` cover saving without document/history edits, persistence
across engine restarts, track-to-return and return-to-track loading, preservation of channel settings/activation/A/B
state, one-step undo/redo, invalid names and incompatible instruments, embedded sampler/drum assets after removing the
source file, and pool reuse on repeated loading. Separate docked-rack, floating-rack and panel UI tests save and load at
1024×600 and 1024×684 in Debug and Release, check undo and count full project reads during level-only changes.
The library tests in `tests/instrumentpresets_tests.cpp` rename and remove presets without project or history
changes, refuse taken, missing and invalid names and check the announcements. The default-preset tests load the default
into new instrument tracks, rack instruments and replaced instruments in one undo step, keep a reselected instrument's
sound, follow a rename and fall back to the instrument's defaults after removing, clearing or losing the preset file.
The UI tests rename, set, clear and remove presets in the docked rack's browser and through the panel's Default Preset
at 1024×600 and 1024×684, step through the panel's factory programs with the previous and next buttons, with undo, and
check that a built-in instrument's browser keeps Revert to Last Setting disabled, also after loading user presets.
`tests/renderinplace_tests.cpp` checks that freeze/unfreeze refusal messages name standalone rack returns, while
render-in-place retains its existing restriction.

The selector test searches by name and category, loads an instrument in one undo step, sorts the Default collection
by vendor, activates another collection with a folder and only its instruments, where the sort options are disabled,
and returns to the Default. The attribute test shows the Attribute Inspector, saves a preset with two attributes and
reads them back; the engine test in `tests/instrumentpresets_tests.cpp` covers empty, unknown and non-text attributes,
replacing them by saving again, renaming, removing and a restart.

`tests/meter_tests.cpp` checks `midiActivity` for an instrument track's input and a return's MIDI track: on after a
note-on and a controller, off 100 ms of audio later and after a note-off, and false for an audio channel. The UI tests
light the slot's Input Options light and the panel's indicator for both instrument types, leave another instrument's
light dark, and put them out again, rendering the audio offline, so no wall-clock time decides. The Window menu test
hides, shows and closes two panels through the menu commands and checks their checked and disabled states.

The third-party instrument tests in `tests/instrumentrack_ui_tests.cpp` scan the test plugins and check that the
selector lists the scanned instrument while leaving the scanned effect out, searches it by name, loads it through
`channel.set`, follows hiding and the active collection, and checks that Add Rack Instrument lists it and creates a
return with it. Another test sets up external instruments and checks that the rack's own selector lists them after the
collection's, tagged External, finds them by the search and with the Default collection sorted, loads one through
`channel.set`, shows it checked while loaded, names it without its prefix in the entry and in the panel's title, and
drops it once it isn't set up any more; and that Add Rack Instrument creates a rack with one and opens its panel. Its
hosted preset browser test uses the test synth with factory presets, waits for background discovery
in the open browser, loads factory and saved user presets with attributes, removes a user preset, follows presets saved
and removed by another client, and checks that Rename, Default and Remove are disabled on factory presets.
`tests/instrumenthosting_tests.cpp` checks that `instrument.createRack` accepts an offered plugin instrument and refuses
an effect, an unknown plugin and a hidden one, that a hosted instrument's parameters and state survive a project save
and load and render the same in process and every hosting mode, and that its state is saved as the instrument device's
state file in the container; `tests/pluginparameters_tests.cpp` checks that a hosted instrument's reported parameters
are listed, set, undone and redone, survive a project round trip, and take the plugin's fresh values on a rescan.
`tests/mcptools_tests.cpp` scans the test synth through MCP, sets a hosted instrument's Volume through `parameter.set`,
plays a part's note and injected MIDI into it and receives what it played and its rendered audio, loads a project file
with a hosted instrument's state and reads the state's parameter values back, creates a standalone rack return playing a
hosted instrument and plays a note from its MIDI track into it, and renders a latency tone beside a plain tone to check
that instrument latency is delay-compensated, and lists, saves, loads, steps and removes its presets through its
channel id.

The hosted instrument tests run the test format's plugins in the test process: Input Options lists a multi-output
instrument's further outputs, activates one, which adds its return's track but no rack entry, and deactivates it again;
the preset browser loads, saves, renames, removes and makes default a hosted instrument's user presets.

The generic editor test uses both a hosted instrument track and a rack instrument at 1024×600. It opens the panel from
the Edit context menu, checks the wheel increment and both Quick Controls assignments, and switches banks from the rack
and the panel. It checks that host and plug-in parameter edits and channel level changes issue no `parameter.list`
calls. Before switching back from the panel, it delivers a nested parameter refresh during a query and verifies the
panel still uses the hosted instrument's compare command. The hosted activation test checks that deactivation silences
the main and active return outputs, preserves the two settings banks and restores playback on both outputs when
reactivated.
