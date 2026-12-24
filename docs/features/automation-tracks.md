# Automation tracks

The project window's automation tracks and their editing (#121, reference manual pp. 870, 872–880): lanes below a
track's own that show its automation lanes ([automation.md](automation.md)) as curves, the static value line, the
parameter selector, and the tools that draw, select, move, scale and erase points. The code is
`src/ui/automationtracks.cpp` (the event display's lanes and tools, `ui::EventDisplay`) and `src/ui/tracklist.cpp`
(the rows, `ui::TrackList`). Every edit goes to the engine as the `automationLane.*` and `automationPoint.*` commands
that MCP and Lua have too, one undo step each; which automation tracks show is view state, like folding, and not in
the project or its undo history.

## In the engine

- **`automationLane.targets`** `{track}` lists what a track's automation tracks can show, in the order they offer it:
  its channel's parameters as `parameter.list` returns them (volume, pan, the panner's sides, mute, audio send levels,
  the built-in instrument's and the plugins' parameters), on a MIDI track routed to an instrument that instrument's
  parameters (#639, [automation.md](automation.md)), then on MIDI and instrument tracks Pitch Bend, Channel Pressure,
  Controller 0 to 127 and Poly Pressure of each pitch, named as the editors name it, Poly Pressure C-2 to G8 (#637; MIDI
  channel 0, from 0 to 1; pitch bend's static value is 0.5; a MIDI track set to a MIDI channel plays them on that one,
  [mixer.md](mixer.md)). Each comes with `group` (`Channel`, `Sends`, the instrument's or plugin's name, a plugin
  parameter's `module` path when it has one, or `MIDI`) and `lane`, the id of the track's lane for it, or 0. Tracks
  without a channel have none. Its result schema describes the items' fields. The event display asks for a track's
  targets again only when the track, its channel, the channel's plugins, the track's lanes (not their points), a MIDI
  track's instrument channel or the project's maximum volume change.

- **`automationPoint.copy`** and **`automationPoint.cut`** `{lanes: [{lane, points?, trim?}]}` (#2876, p. 878) copy
  points of one or several lanes, all of a lane's without `points`, to a clipboard of their own, apart from the range
  clipboard and copied automation; `automationPoint.copied` reports it. Cut removes them too, in one undo step. A new or
  loaded project empties the clipboard.
- **`automationPoint.paste`** `{position?, lane? | target?}` pastes them at the project cursor or position in one undo
  step and returns the new points. Each lane's go back onto their lane, one that is gone being added again, or, copied
  from one lane, onto `lane` or a `target` (`{track, target}` or `{bus, target}`), whose lane the paste adds if it has
  none. The copies replace the lane's points from the first copy's position to the last one's and keep their shapes,
  bends and terminators; the curve outside runs to and from them, without added points, as with a move. Their distances
  are kept in the time base they were copied in, beats or time, also on a track of the other one. Volume and send level
  keep decibels; between other parameters a value keeps its place between the minimum and the maximum. A step curve's
  points go onto a step curve only, a ramp's onto a ramp only, and a trim curve's onto a volume lane's trim curve. A
  paste past the longest project's end is refused.
- **`automationPoint.duplicate`** `{lane, points: [{id, position, value, ...}], trim?}` adds copies of points with
  those changes, replacing the points where they land, without the clipboard.

## Automation tracks

```
.event-area
  .automation-lanes                    over the event lanes
    .automation-lane[lane=<id>]        at its lane; .off while it doesn't read
      curve.static-value               the static value line, dashed
      curve.automation-curve           the curve with its points, selected ones larger
      curve.trimmed-curve              the curve it plays with its trim curve; .trimmed on the lane while it has one
      curve.combined-curve             a volume lane's: what its channel plays through its VCA faders (link-groups.md)
      curve.trim-curve                 with Trim on, the trim curve its tools edit; .trimming on the lane then
  .automation-editor                   around the selected points, .shown
#track-list listitem
  button.automation-toggle             Show/Hide Automation, .checked while shown
  .automation-rows
    .automation-row[lane=<id>]
      button.automation-parameter      opens the parameter selector #automation-parameter-menu
      button.toggle.automation-read    Read, .checked
      button.toggle.automation-write   Write, .checked while the lane writes, .writing while a pass runs on it;
                                       a click while it writes punches the lane out (automation.punchOut)
      button.automation-append         Append Automation Track
```

- **Lanes.** An automation track is a lane of the event display of its own, 40 dp high (times vertical zoom), below
  its track's lane and those of the track's other automation tracks. `EventDisplay::laneAutomation()` names its
  automation lane per display lane (0 for a track's own), and `laneTracks()` its track. The track list's row reaches
  down over them; the track's height still drags at its own lane's lower edge.
- **Showing and hiding** (p. 880): Show/Hide Automation in a track's lower left corner, 16 dp square, left of the name
  and above the 4 dp at the row's lower edge that size the track (2 dp in the lowest rows, 20 dp), so that the
  selection frame and the separator to the next row stay whole (#1773), or the track list's context menu (Show/Hide
  Automation for the selected tracks, Show All Used Automation, Hide All Automation; `track.toggleAutomationSelected`,
  `track.showUsedAutomation`, `track.hideAllAutomation`; Show All Used Automation adds to the automation tracks that
  show, unused ones too). Showing a track's automation shows its lanes with points, or else its first lane, or else
  its first parameter (volume on tracks with audio) without a lane. Append Automation Track shows the next parameter
  in `automationLane.targets`' order that no automation track shows, with its lane or without one. Selecting a track
  with the keys scrolls it into view with its automation tracks, as far as they fit (`TrackList::reveal`). A new or
  loaded project (`project.reset`) starts with none open and no points selected, since its tracks, lanes and points get
  the old project's ids again.
- **Unadded lanes** (#1918): an automation track whose parameter has no lane on the track shows an unadded lane
  (`EventDisplay::unaddedLane`, shaped like `project.get`'s lanes, with read off and no points, its id above the
  project's), so that opening automation tracks changes neither the project nor its undo history. The first points a
  tool draws on it add the lane, which reads, in their undo step: the lane's `history.transaction` and then the
  points' with the same merge key. Pasting onto it adds the lane in the paste's own undo step, through
  `automation.paste`'s targets, only where the paste pastes ([copy-automation.md](copy-automation.md)). A lane that
  goes while its automation track shows, as when that step is undone, leaves the track showing its parameter unadded,
  and a lane that comes for an unadded lane's parameter, as on redo, takes its place. Read and Write do nothing on an
  unadded lane, and copying selected automation tracks leaves them out.
- **Parameter selector** (p. 880): the parameter's name opens a menu with a search field, which narrows the track's
  parameters to those whose name (not its RML, where `&`, `<` and `>` are entities) has the text in any case; Remove
  Parameter (`automationLane.remove`, p. 878), Remove Unused Parameters (the track's lanes without points, p. 880),
  Freeze Trim (the lane's trim curve into its curve with `automation.freezeTrim`, p. 889, disabled on an unadded lane or
  one without a trim curve), and on a plugin's lane Show Only Automation Tracks of the plugin. The most recently touched
  parameters, as `automation.touched` lists them, come at the top of the list, above the rest in
  `automationLane.targets`' order ([automation-panel.md](automation-panel.md)). Picking a parameter shows its lane in
  that automation track, or the parameter unadded if the track has none; it is no undo step, and a lane the track showed
  stays in the project. Remove Parameter and Remove Unused Parameters close the automation tracks they take, unadded
  ones too. With the Last Touched Parameter setting `nextAutomationTrack`, Append Automation Track shows the last
  touched parameter that no automation track shows, and with `atTop` a touched parameter's automation track moves to the
  top of its track's ([automation-panel.md](automation-panel.md)).
- **Curves** (p. 870): ramps for continuous parameters, steps for on/off and stepped ones, as the engine plays them.
  A lane's values fill its height from its parameter's minimum to its maximum; volume from -60 dB to the project's
  maximum, like the mixer's fader, with silence at the bottom. A lane that doesn't read is grayed out (`.off`).
  Gaps (p. 881, [virgin-territory.md](virgin-territory.md)) have no line: from a terminator point up to the next
  point, and with virgin territory before the first point and after the last one (`ui::CurvePoint`'s `terminator`,
  `ui::Curve::setVirginTerritory`). The display asks for the project again on `automation.changed`, since virgin
  territory is no undo step.
- **Static value line** (p. 870): a dashed line at the parameter's static value (`automationLane.targets`' `value`)
  while the lane has no points or doesn't read.

## Busses

The reference shows an input or output channel in the track list once its W is on (p. 238). So the track list and the
event display have a row below the tracks for each input or output bus that has Write Automation on or has automation
lanes (#2761, [channel-strip.md](channel-strip.md)); the others have none.

- **The row** has the bus's name, R and W, which are the mixer's R and W of the bus, and Show/Hide Automation. Its
  automation tracks show, edit, append and pick the bus's lanes as a track's do, from `automationLane.targets` with
  `bus`. It goes with the bus's last lane once W is off, and with the bus; if W brings it back without a lane, its
  automation tracks are hidden.
- **In the project the UI shows** (`EventDisplay::project()`), the tracks end with one of type `bus` per row, without a
  channel, and the bus's lanes have its id as their `track` (`EventDisplay::addBusRows`): the engine's `project.get`
  has them with track 0 and `bus`. `EventDisplay::isBus()` tells them apart, for the commands that take `bus`.
- **Selecting it.** The automation functions for selected tracks (Copy, Paste and Delete Automation, Fill Gaps),
  Show/Hide Automation and Rename take a selected bus's row (`TrackList::selectedRows()`); every other command works on
  the selected tracks (`TrackList::selection()`), which leave it out.
- **Its place and height.** Busses stay below the tracks: their rows don't drag, and a track dropped on one goes below
  the last track. Their heights are in the track layout as tracks' are ([track-list.md](track-list.md)).
- **Selection ranges** take the automation of the busses whose rows they span. Such a range moves in time only, and
  pasted automation of a bus goes back onto it ([range-editing.md](range-editing.md)).

## Tools

A click with a tool turns reading on (p. 873), in the same undo step as the points. Snapping applies where a click
places a point and where a moved point lands ([snap.md](snap.md)); Ctrl with Alt or Shift turns it off for a move
(p. 877).

| Tool | Click | Drag |
|---|---|---|
| Object Selection | On a point: selects it, on one of several selected points only it (Ctrl or Shift: adds or removes it); elsewhere, but on a Bézier handle (below), adds a point and ends the selection (Ctrl or Shift: keeps it) | A selected point moves the selection in time and value, and a continuous selection replaces the points where it lands (pp. 877-878), none when the times stay, so a jump's other point does; with the keys held at the press, Ctrl: across or up and down only, Alt: copies it (below), Ctrl with Alt or Shift: unsnapped. From an empty spot a rectangle selects the points in it (Ctrl or Shift: adds them) |
| Draw | Adds a point | Draws a curve: the points drawn, reduced to those that stray more than 2 dp from the line between their neighbours (p. 873), replace the points in its range |
| Line | | Replaces the points in its range with a line, a parabola (fast at first when drawn rightwards), or a sine, triangle or square wave between the start's and the end's value with periods of the grid as zoom adapts it (p. 874); not on step curves |
| Erase | Removes the point | |

- **Bézier handle** (pp. 874-875): with the Object Selection tool, the mouse on a ramp segment between two points,
  straight or bent, shows a handle half way along it. Dragging it up or down bends the segment so that the handle
  follows the mouse, as far as `curve` goes (-1 to 1, `engine::automationBend`), previewed while dragging and set in
  one undo step with `automationPoint.set` on the release. A click on the handle adds no point, and a double click on
  it makes the segment linear again. There is none on a step, from a terminator, and between points less than 20 dp
  apart or whose values are less than 4 dp apart (almost level).
- **Trim curve** (p. 888): while Trim is on for all tracks or for the lane's track, a volume lane's automation track has
  the trim curve in its middle, a level line at 0 dB as long as it has no points, and every tool, the event editor, the
  Bézier handle, Delete and the info line edit it instead of the lane's points. It shows as many dB as the lane, half of
  them up and half down (33 dB either way with a maximum of 6 dB), so that it and the curve it plays move alike; a
  larger change shows at the edge and keeps its value when its point moves in time only. With the Object Selection
  tool a drag of the curve itself, off its points and the Bézier handle, moves all of it up or down in one undo step, as
  far as every point stays on the lane, with a point at the project start if it has none there (before its first point a
  trim curve is 0); a click on it adds a point. The lane's own curve is lighter then, without handles, and the curve it
  plays darker, also while dragging. On a lane without points a trim curve has nothing to trim. With Trim off the tools
  edit the lane's points again, and the trim curve shows only in the curve it plays.
- **Automation event editor** (p. 876): with two or more points of one ramp curve selected, a box around them. Its
  top border's middle scales them vertically from the box's bottom, its top corners tilt the left or right part, the
  rest of its top moves them up or down, and its bottom border stretches them in time from the box's left.
- **Copying points** (#2876, p. 878). An Alt-drag of a selected point, or from anywhere inside the event editor's box
  (around a step curve's points too, where no box shows), copies the selection to where it lands, previewed and in one
  undo step; one that keeps the times copies nothing. Cut, Copy and Paste (`edit.cut`, `edit.copy`, `edit.paste`) act on
  the selected points. Paste pastes what was copied last, points or a range: points at the project cursor, onto the one
  selected automation track if its parameter takes them (unadded, its lane comes in the paste's undo step), else onto the
  lanes they came from. The copies are selected then, but those on automation tracks that don't show.
- **Select All Events** (`automation.selectAllEvents`) in the context menu of an automation track, in the event display
  and in the track list, selects all points of the selected automation tracks. A left press on an automation track in the
  event display, with any tool but zoom and play, selects only it, a right click selects it unless it is selected
  already, and a right click elsewhere in the display deselects the automation tracks. An automation track stays
  selected when its lane is added, as by a paste, and when undo takes that lane again.
- **Escape** cancels a drag on an automation track: nothing is edited, and after a rectangle the points selected
  before the press that are still there and show are selected again (not a range or events). An edit that the engine refuses is reported in the event display, and its preview goes.
- **Copying automation to other tracks** (pp. 878–879) selects automation tracks in the track list and copies
  their automation, or that of tracks, between the locators: [copy-automation.md](copy-automation.md).
- **Other tools.** The zoom and play tools work on automation tracks as on the track's own lane: the play tool
  auditions and scrubs an audio track from its automation tracks too. A press with the range selection, split, glue,
  mute, comp, time warp or color tool does nothing there.
- **Writing** (p. 872): while a write pass runs on a lane (`automation.writing`), its automation track turns red (the
  row in the track list and the lane's `.writing` class) and the row's delta indicator (`.automation-delta`) shows how
  far the value last written is from the previously automated one (`writingDeltas`, in dB on volume and send level
  lanes), hidden where the lane had no automation. Both end with the pass ([automation.md](automation.md)).
- **Delete** (`edit.delete`, Backspace) removes the selected points (p. 878). Selecting events or a range deselects
  the points, and the other way round, and so does hiding their automation track; points and selected markers or time signature events deselect each
  other too (`AppUi`, #2011), so that Delete deletes what was selected last. The selection is the display's
  (`EventDisplay::selectedPoints()`), also in the display's attribute `automation-selection` as `lane:point` pairs.

## Not yet

Automation track heights of their own, the automation panel's Show options
([automation-panel.md](automation-panel.md)), quick vertical scaling of one segment (p. 877),
the editor's compress, relative and absolute centre scaling, Range Selection on automation tracks with its added points,
Alt with the object selection tool to draw, Duplicate and Repeat on points, the Fill options while the trim curve is edited by hand in stop mode
(p. 888; a drag moves all of it whatever they say), a selection with unselected points in it that can't move past other
points (p. 878), Shift to set the line tool's period, Open Plugin Editor, and automation of the channel strip's sections
(#658).

## Checks

- `tests/parameter_tests.cpp`: `automationLane.targets` on audio, MIDI, instrument and marker tracks, with lanes.
- `tests/automationpanel_ui_tests.cpp`: the parameter selector's recently touched parameters at the top, Append
  Automation Track showing the last touched one with `nextAutomationTrack`, and Show at Top moving the touched
  parameter's automation track to the top ([automation-panel.md](automation-panel.md)).
- `tests/automationtracks_tests.cpp` drives the app's project window with `ui::Automation`: showing a track's automation
  shows its first parameter unadded, level with its row, with the static value line; Show/Hide Automation inside its
  track's own part of the row at every track height; Append Automation Track; the parameter selector with its search,
  picking a parameter without an undo step, Remove Parameter on an unadded lane and on a lane with points, whose
  automation track stays closed, Remove Unused Parameters closing its automation track, and Freeze Trim freezing only
  its lane's trim curve in one undo step, disabled without a trim curve and on an unadded lane; opening and picking
  changing neither the project nor its undo history, and the first points adding their lane in their undo step, whose
  undo leaves the automation track unadded and whose redo puts the lane back; hiding, Show All Used Automation, Hide All
  Automation and the selected tracks' command; the draw tool's click and curve, the line tool's line, square, sine,
  triangle and parabola, nothing on a step curve, the erase tool, and reading off with the static value line; selecting
  points with clicks, Ctrl and a rectangle, the event editor's vertical scaling and moving, moving points by a drag,
  Delete, and selecting events deselecting points, points and markers or time signature events deselecting each other,
  also through the markers window's Sync Selection, with Delete deleting what was selected last; a Ctrl-drag of selected
  points in one direction, a Ctrl-click that deselects one, the editor's tilt left, tilt right and stretch; a move that
  snaps the pressed point, and Ctrl with Shift or Alt that turns snapping off; a moved selection that replaces the point
  where it lands, in its preview and in one undo step, a click on one of the selected points, a click on an empty spot
  that ends the selection, a Ctrl-restricted move released after Ctrl, and a range that deselects points; a vertical
  move of one of a jump's two points that keeps the other; the zoom tool on an automation track, the play tool
  auditioning and scrubbing its track there, Show All Used Automation keeping an unused automation track open, and
  selecting a track with the keys that reveals its automation track; Show Only Automation Tracks of a plugin; a new
  project without the old one's open automation tracks and selected points; the curve's terminators and virgin territory
  following `automation.set`; a volume lane's trimmed curve over its points while it keeps a trim curve, gone once it is
  frozen.
  The Bézier handle: hover, only with the Object Selection tool, drag with its preview, commit as one undo step, double
  click to reset, none on the lane's own curve with Trim on, on a step, a level line or a short segment.
  With Trim on for all or for the track: the trim curve in the middle, the lane's points left as they are; a click, a
  point's drag with the played curve following, Delete, the line, draw and erase tools and the Bézier handle on it; a
  point past the edge that keeps its value; a drag of the whole curve with and without a point at the start; a pan
  lane's points still edited; and Trim off again.
  Busses: a row that comes with the bus's W, whose automation track adds the lane with the first point, R and W, the
  static value line, and the row that goes with the last lane and comes back closed; copying, deleting, pasting onto an
  unadded automation track and renaming a selected bus while no track command takes it, Up and Down; dragging a track
  onto a bus's row, its height, and copying, pasting, deleting and moving a selection range on it.
  The clipboard: Copy, Cut and Paste of selected points, Paste taking the range or the points copied last, onto a
  selected unadded automation track in one undo step, again onto the same one, which stays selected, also after
  undo, onto the one pressed last, also with two selected before, and past one whose step curve doesn't
  take them; Alt-drags of a point and from inside the box, on a step curve too, with their preview, one back to its start
  and one refused; Escape in a copy, a move and a rectangle, also with a point gone since the press; Select All Events from both context menus and after a right
  click elsewhere; no points selected on hidden automation tracks.
- `tests/automationclipboard_tests.cpp`: `automationPoint.copy`, `cut`, `paste` and `duplicate`: the replaced range and
  its edges, shapes, bends, jumps and terminators, several lanes, other parameters and ranges, step curves, musical and
  linear tracks over a tempo change, busses, targets without a lane, lanes that are gone, trim curves, Automation Follows
  Events, the longest project's end, the other clipboards, a new project, and what is refused.
- `tests/inspector_tests.cpp`: the info line with a trim curve's point, its value as a change and no Terminator.
- `tests/automation_tests.cpp`: `automationCurveAt` gives back the curve from where the segment's middle is.
- `tests/tracklist_tests.cpp`: a written automation track turning red in the track list and the lane, its delta
  indicator showing the deviation from the previous curve and following the value, both gone when playback stops.
- `tests/canvas_tests.cpp`: a curve's lines with a terminator in the middle and at the end, with virgin territory,
  and scrolled to start after a terminator; the level before a trim curve's first point.
