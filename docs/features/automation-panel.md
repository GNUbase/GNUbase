# Automation panel

The automation panel (#123, reference manual pp. 882–894): a panel of the project window's right zone that can also open
in a window of its own, with an Operations page and a Settings page, in a horizontal or a more compact vertical view.
The code is `src/ui/automationpanel.{h,cpp}`, registered in `src/app/appui.cpp` like the other panels
([docking.md](docking.md)); the lanes and their points it works on are in [automation.md](automation.md) and
[automation-tracks.md](automation-tracks.md).

## Opening and layout

- **Opening** (p. 882): Project > Automation, or the key command `window.automation` (F6 by default), opens the panel
  as the right zone's active tab, with the zone shown; a panel in a window of its own comes to the front, as
  [docking.md](docking.md) describes. The toolbar's Open Automation Panel button (`#open-automation-panel`) runs
  `window.automation` too: it is in the toolbar's Automation Mode section (p. 59), which is hidden by default and
  shown with the toolbar's setup pane, like the Nudge section. The tab menu's Open in Separate Window and Dock move it
  between the zone and a window of its own.
- **Automation Mode section** (p. 59): beside Open Automation Panel, the toolbar's section has Automation Follows
  Events (`#automation-follows-events`), a toggle for `automation.set`'s `followsEvents` (automation follows moved
  events and parts, [automation.md](automation.md)), and the Global Automation Mode (`#global-automation-mode`), whose
  pop-up menu `#automation-mode-menu` sets the write mode (`writeMode`: Touch, Auto-Latch or Cross-Over, p. 885) and
  checks the current one, which the button shows. `ui::EventDisplay` sends `automation.set` and shows both from
  `automation.get` and `automation.changed`, whichever client changed them; they are the user's settings, not the
  project's.
- **Read and Write for All Tracks on the toolbars** (pp. 58, 447, 871): R and W (`button[automation-all="read"]` and
  `"write"`) in the State Buttons section of the project window's toolbar and on the mixer's run the key commands
  `automation.readAll` and `automation.writeAll`, which have no default keys. Unlike the panel's buttons, they are
  `.checked` as soon as any lane reads, or any track, bus or lane writes; a click then turns all off, else on. While
  automation is being written, W punches out instead and the tracks stay write-enabled, as a track's own W (p. 872).
  Both send `automation.switchAll` with `toggle`. A project window too narrow for all its sections gives up W and R
  before any section (`fit="spare"`, [docking.md](docking.md)): with the default sections below about 1430 and 1410 dp,
  and the whole section, M, S and L too, below about 1260 dp. The code is `src/app/appautomation.cpp`.
- **`automation.switchAll`** with `read` or `write` switches every track and bus in one undo step: `read` every lane's
  reading; `write` the Write Automation of every track with a channel and of every bus, which turns the lanes' reading
  on with it, and off also the lanes' own `write`, punching running passes out and releasing the lanes that a jump of
  playback blocked, as `track.set` does. It makes no step when nothing changes. `toggle` with `read` or `write` alone
  lets the engine work out the new state, so that two quick presses switch twice; with `write` while a write pass runs it
  only punches out and releases the blocked lanes. The panel's R and W and the toolbars'
  use it.
- **Edit > Automation Follows Events** (p. 874, `automation.followsEvents`) switches the same setting as the toolbar's
  toggle, checked while it is on.
- **Views** (p. 883): the view switch in the panel's tab row switches between the horizontal view, where the pages lay
  their controls out in rows, and the vertical one (the state class `.vertical` on `.automation-panel`), where they
  lay them out in a column. The user setting `ui.automationPanel` keeps the view and the shown page (`view`
  `horizontal` or `vertical`, `page` `operations` or `settings`), and Used Only below (`usedOnly`), so MCP and Lua
  switch them too with `settings.set`.
- **Pages**: the Operations tab and the Settings tab of the tab row switch the pages; the shown page gets `.checked`
  on its tab and `.hidden` leaves the other page.

## Operations page

- **Read, Write and Suspend for all tracks** (p. 885): the top section's R, W and A buttons (`button[all="read"]`,
  `"write"`, `"suspend"`). R is `.checked` while there are automation lanes and all of them read; a click turns every
  lane's `read` on, or off. W is `.checked` while every track with a channel and every bus has Write Automation; a click
  sets `writeAutomation` on all of them, and turning it off also clears the lanes' own `write`. Both send
  `automation.switchAll`. A suspends the reading and the writing of every parameter group, or
  of none when it is `.checked`.
- **Suspend Read and Suspend Write** (pp. 892–893): a column of buttons each
  (`button[suspend="suspendRead"][group="eq"]` and so on), one per parameter group of [automation.md](automation.md) and
  Set All (`group="all"`), which suspends every group, or none when any is suspended.
- **Write modes, Trim and Fill** (pp. 884–891): the top section's Touch, Auto-Latch and Cross-Over buttons set
  `automation.set`'s `writeMode` (`touch`, `latch` or `crossover`, pp. 885–887), and Trim toggles its `trim` (p. 888);
  the column headed Fill has To Punch, To Start, To End, Loop and Gaps for `fillToPunch`, `fillToStart`, `fillToEnd`,
  `fillLoop` and `fillGaps` (pp. 890–892). A click turns a Fill option on for the next pass (with its `...Once` flag), a
  second one keeps it on and shows a lock (`.locked`), a third turns it off. The buttons are `button[mode="..."]` and
  `button[setting="..."]`, show `.checked` from `automation.get`, and follow `automation.changed` and `project.reset`,
  whichever client changed the settings.
- **Show options** (p. 893): the column headed Show has a button per parameter group (`button[run="automation.showEq"]`
  and so on), which runs a UI command in the project window: `automation.showVolume`, `showPan`, `showEq`,
  `showDynamics`, `showSends` or `showInserts`. Every track and bus row then shows the group's automation tracks, with
  their lanes or without one, and no others: the manual doesn't say what happens to those that show, and an overview of
  one parameter is what the options are for. A group with several parameter sets shows one of them, on all tracks the
  same, and a repeated click the next, after the last the first again: the pan and the combined panner's two sides, an
  equalizer band, the gate, the compressors, the limiters with the maximizer, the tools' switch and type with the
  de-esser, the envelope shaper or the saturation, a send, or eight parameters of an insert, those of the first slot
  first. The sets are `automationLane.targets`' `parameterSet`, the groups its `parameterGroup`. Used Only
  (`button[option="usedOnly"]`) limits them to automation tracks with automation, and skips the sets without any. Show
  Used and Hide All are the track list's `track.showUsedAutomation` and `track.hideAllAutomation`. Which automation
  tracks show is view state, so none of this changes the project ([automation-tracks.md](automation-tracks.md)).
- **Automation Functions** (p. 889): the menu button opens `#automation-functions-menu` (in the project window's and
  the panel window's document), whose items run as the panel runs them:
  - Delete All Automation in Project sends `automation.delete`;
  - Delete Automation of Selected Tracks and Delete Automation in Range run the UI commands
    `automation.deleteSelectedTracks` and `automation.deleteInRange` in the project window (`ui::TrackList` sends
    `automation.delete` with the selected tracks, or with the locators from `transport.get`); selected busses' rows
    count as tracks here and for Fill Gaps, and every bus as a track of the project (#2761);
  - Fill Gaps on Selected Tracks and Fill Gaps with Current Value (Selected Tracks) run the UI commands
    `automation.fillGapsSelectedTracks` and `automation.fillGapsCurrentValue`, which send `automation.fillGaps` with
    the selected tracks, the second with `currentValue` (see Fill Gaps below); without a selected track they do
    nothing;
  - Freeze All Trim Automation in Project sends `automation.freezeTrim` without a lane or tracks, which freezes the
    trim curve of every lane that keeps one ([automation.md](automation.md)), in one undo step;
  - Freeze Trim Automation of Selected Tracks runs the UI command `automation.freezeTrimSelectedTracks` in the
    project window, which sends `automation.freezeTrim` with the selected tracks (p. 889); without a selected track it
    does nothing;
  - Copy and Paste Automation of All Tracks, of Selected Tracks and of Selected Parameters run the track list's
    commands of [copy-automation.md](copy-automation.md) (`track.copyAutomationAll` and so on).
- **Fill Gaps** (p. 889): **`automation.fillGaps`** fills the gaps of the given tracks' automation curves (default
  every track's), one undo step, with virgin territory or after terminator points
  ([virgin-territory.md](virgin-territory.md)). With Fill Gaps on Selected Tracks, a gap between two sections of a
  lane's curve, from a terminator point to the next point, gets the terminator's value, which no longer ends the
  curve, and a point with that value one millisecond before the next section's first point ramps to it. With
  `currentValue`, Fill Gaps with Current Value (Selected Tracks), the gap gets the parameter's static value instead,
  as `automationLane.targets` lists it, the curve jumping to it at the gap's start. A MIDI channel's CC 7 and CC 10
  lanes that play on its MIDI channel, which on a track set to one is every lane's, get its MIDI volume and pan
  (`channel.set`'s `midiVolume` and `midiPan`, 0 to 1 as the lane's values) when they are set, as they play in the
  gaps ([mixer.md](mixer.md)); other lanes of MIDI controllers, pitch bend and pressure have no static value and keep
  the terminator's value. A volume lane with a gap to fill gets its trim curve frozen first, so that the gap plays the
  value it is filled with ([automation.md](automation.md)). On mute and stepped parameters' lanes the new points are
  steps, as on every point of theirs. The gaps before a lane's first and after its last point stay, as there is no
  section on their other side. With no gap to fill the project stays unchanged.

## Settings page

The options of p. 893–894, which `automation.get` returns and `automation.set` changes, so MCP and Lua set them too;
the panel follows `automation.changed`, whichever client changed a setting, and `project.reset`, when another project
brings its own, and shows a refused value as the setting is again.

- Show Data on Tracks (`showDataOnTracks`, on by default), a checkbox: the automation tracks show the waveforms and the
  parts' notes and controllers of their track's own lane, dimmed behind their curves, as far as the track shows them
  itself (Part Data Mode, Smallest Track Height to Show Data).
- Use Virgin Territory (`virginTerritory`) and Continue Writing on Transport Jump (`continueOnTransportJump`):
  checkboxes.
- Reveal Parameter on Write (`revealOnWrite`), a checkbox: as the writing of a lane begins (`automation.writing`), its
  track shows its automation track, below those that show. One hidden while it is written stays hidden.
- Last Touched Parameter: a list of Off, Show at Top and Show on Next Automation Track (`lastTouchedParameter`).
- Return Time in seconds (0 to 10), Reduction Level in percent (0 to 100, default 50) and Spike Detection Range in
  milliseconds (0 to 200): text fields, sent when Enter is pressed or the field loses the focus, not while typing
  (#2963). Enter and Escape take the focus out of the field, so that Space starts playback again; Escape, and text that
  isn't a number or that the engine refuses, bring the setting back.
- Freeze Trim: a list of Manually, On Pass End and On Leaving Trim Mode (`freezeTrim`).

They are the project's ("general automation adjustments for your project", p. 893): saved with it (in GNUbase's
entry of the file, as `automationSettings`; a file from before has the defaults), a new project starts with the
defaults, and a change modifies the project (`project.revision`) without being an undo step. `followsEvents`, the write
mode, `trim` and the fill options stay the user's ([automation.md](automation.md)).

## Last touched parameters

`parameter.set` and `channel.set` (the fader's volume, the pan, panLeft and panRight, the mute button — as the mixer,
the inspector and the track list send them — and the pre, equalizer and strip section settings that its pre, eq and
strip change) record the parameter they set as the last touched one (the panel's Last Touched Parameter, p. 894):
**`automation.touched`** lists them, most recent first, at most 16, each with its `track`, `channel` and `target`; a
new or loaded project starts with none. Both announce the list in the event `automation.touched`, which has `held`
false when `parameter.set` got that, as from a MIDI remote control, once per call that touched a parameter, also when it was the last touched one already (QC Learn Mode in
[quick-controls.md](quick-controls.md) takes each as a touch); `history.changed` leaves the event out of a step's
`events`, so a fader drag's steps still read no project. In the project window:

- The parameter selector lists the track's recently touched parameters at the top (p. 880), above the rest in
  `automationLane.targets`' order.
- With `lastTouchedParameter` `nextAutomationTrack`, Append Automation Track shows the last touched parameter that no
  automation track shows, instead of the next in order.
- With `atTop`, touching a parameter whose automation track its track shows moves that automation track to the top of
  the track's.

## Checks

- `tests/automation_tests.cpp`: the Settings page's options on `automation.get` and `automation.set`, with their
  ranges and enums refused, as settings not undo steps that change the project, saved with it and read back, a file
  without them or with values out of range having the defaults, a new project the defaults, and a failed transaction
  leaving them as they were; `parameter.set` and `channel.set` recording the last touched parameters, most recent first,
  deduplicated, capped at sixteen and cleared by a new project, both with `automation.touched` events, also the section
  parameters that `channel.set`'s pre, eq and strip change; `automation.delete`
  removing whole lanes of the given or every track, or cutting the automation out of a range on all tracks as
  `range.delete` cuts it — the curve's values held at the range's edges, a gap with virgin territory — one undo step,
  with its events, and a range that deletes nothing leaving no step.
- `tests/lua/automation.lua`: `automation.fillGaps` filling a gap with the value before it and ramping to the next
  section one millisecond before it, on a linear and a musical track, with the current value instead, a MIDI
  channel's MIDI volume in its CC 7 lane, also on a track set to another MIDI channel, and a pitch bend lane keeping
  the terminator's value, one undo step that undo takes back, a mute lane's filled gap in steps, leaving the curve's
  end, the tracks not given and, with nothing to fill, the history and the project's revision as they were.
- `tests/automationwrite_tests.cpp`: `automation.switchAll` on lanes, tracks and busses, its undo step, none without a
  change, the punch out, its `toggle` and a lane blocked by a jump released; the write mode and Automation Follows
  Events after a restart, set alone, in a transaction and as user settings, unchanged by a failed transaction, each
  saved without the other, and a mode that couldn't be saved kept; a one-shot fill option off again once no lane writes, and Suspend Write punching a
  group out and keeping it out of passes; `tests/automation_tests.cpp`: Suspend Read of a group not playing, saved with
  the project.
- `tests/automationpanel_ui_tests.cpp`: R and W on both toolbars, lit by one lane, track or bus, switching all, twice
  in a row too, and punching out, and gone from a narrow window's toolbar before M, S and L; the key commands; Edit > Automation Follows Events, also after a restart; F6, the Project menu and the toolbar's Open Automation Panel button, in its
  Automation Mode section hidden by default, open the panel in the right zone; the section's Automation Follows Events
  toggle and Global Automation Mode menu setting `followsEvents` and `writeMode` and showing a change from another
  client; the horizontal and vertical views and the two pages, kept in `ui.automationPanel`; the Operations page's write
  mode, Trim and Fill buttons showing and changing the settings and following a change from another client, a Fill
  button going on for one pass, locked and off; its R, W, A and Suspend buttons acting on all tracks; the Settings page
  showing and changing the settings, a refused value shown as the setting is again, decimals typed one key at a time,
  Enter and Escape leaving the number fields so that Space plays, an engine change and a new project's settings showing
  in the panel; the Automation Functions menu deleting all automation in one undo step, undone and redone, filling the
  selected tracks' gaps with the value before them or the current value, and freezing the trim curves of every track,
  selected or not, in one undo step that undo takes back, and of the selected tracks only; the parameter selector's
  touched parameters at the top, Append Automation Track showing the last touched one with `nextAutomationTrack`, and
  Show at Top moving the touched parameter's automation track to the top; the Show buttons opening a group's automation
  tracks on all tracks, stepping through its sets, with Used Only, Show Used and Hide All, starting over after a
  group with nothing to show and in a new project, and leaving the project as it was; Show Data on Tracks putting a
  part's notes and an audio event's waveform on their track's automation tracks and taking them away; Reveal
  Parameter on Write opening the automation track of a parameter as it is written, off and on, and leaving one hidden
  meanwhile hidden.
- `tests/parameter_tests.cpp`: the parameter groups and sets of `automationLane.targets`.
