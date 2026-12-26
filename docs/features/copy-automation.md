# Copying automation to other tracks

Copy and paste of the automation between the locators (#125, reference manual pp. 878–879): of all tracks, of the
selected tracks or of the selected automation tracks' parameters, onto the same tracks in another range, onto other
tracks or onto other tracks' parameters. It builds on the automation lanes ([automation.md](automation.md)) and the
automation tracks ([automation-tracks.md](automation-tracks.md)). The engine part is in
`src/engine/document/eventedits.cpp`, next to range editing ([range-editing.md](range-editing.md)), whose automation
cuts and pastes it shares; the track list's commands are in `src/ui/tracklist.cpp`.

## In the engine

- **`automation.copy`** `{start, end, tracks | lanes}` copies the automation between start and end (project samples,
  default the locators) of every track and every input and output bus, of the tracks (or busses, by id) or of the lanes,
  as `range.copy` copies a range's automation: each lane with points, with the curve's values at the range's edges and
  its gaps, as it plays with a trim curve it keeps apart. It has a clipboard of its own, apart from the range and point clipboards,
  keeps it outside the project and its undo history, and returns how many lanes it copied; so does its event
  `automation.copied` `{lanes}`. With tracks it keeps every one of them in their order, also those without automation,
  for the paste onto tracks. A new or loaded project clears this clipboard (`project.reset`).
- **`automation.paste`** `{start, end, tracks | lanes and targets}` pastes it between start and end, one undo step
  (Paste Automation), and returns the lanes it pasted into:
  - without tracks and lanes each lane goes onto its own track (Paste Automation of All Tracks), in the new range;
  - onto tracks, the copied tracks go onto them from the top, the first onto the first; a single copied track goes
    onto each of them; a copied track without automation leaves its target as it is;
  - onto lanes, each gets the copied lane of its parameter, if there is one; and so does each of the targets, parameters
    of tracks or busses as `{track, target}` or `{bus, target}` (the target as `automationLane.add` takes it), whose
    lane is added only then (#2018). A paste that pastes nothing changes nothing and leaves no undo step.
- **Other parameters.** A track takes the copied parameters it has and leaves out the others: volume, pan and mute on
  tracks with audio channels, a VCA fader's volume on VCA tracks, MIDI controllers, pitch bend and channel pressure
  on MIDI and instrument tracks, an instrument's parameters on a track with the same instrument, and a plugin's
  parameters only when the slot at the same place holds the same plugin (p. 878). A bus takes the channel strip's
  parameters (#2761). The track's lane for the parameter
  gets the automation, and is added if it has none.
- **Lengths** (p. 879). The paste replaces the automation in the range, and the curve outside goes on as before, as
  `range.paste` does. A range shorter than the copy cuts it at the curve's value there; in a longer one the copy's
  last value holds up to the range's end.
- **Trim curves** (#2485). A lane the paste lands in gets its trim curve frozen first, with Trim on or off, so that it
  plays what was copied, as with `range.paste` ([automation.md](automation.md)).

## In the track list

```
#track-list listitem
  .automation-row[lane=<id>]    .selected while its automation track is selected
```

- **Selecting automation tracks.** A click on an automation track's row (not on its buttons) selects it, Ctrl or
  Shift adds or removes it; a click on a track's own row deselects them. A right click on an automation track that
  isn't selected selects it, for the context menu. In the event display a left press on an automation track selects only
  it, a right click does as on its row, and a right click elsewhere deselects them all, also those chosen for the copy
  commands ([automation-tracks.md](automation-tracks.md)). `TrackList::selectedLanes()` has them. An unadded automation track
  (one whose parameter has no lane yet, #1918, [automation-tracks.md](automation-tracks.md)) has nothing to copy, so
  the copy leaves it out; the paste sends it as its track and target in `automation.paste`'s targets, so that its
  lane comes in the paste's undo step, and only if the copy has its parameter and the paste succeeds (#2018).
- **Commands** in the track list's context menu and as key commands (without keys of their own, as in the reference
  manual): `track.copyAutomationAll`, `track.copyAutomationSelected` and `track.copyAutomationSelectedParameters`
  (Copy Automation of All Tracks, of Selected Tracks, of Selected Parameters (Locator Range)), and
  `track.pasteAutomationAll`, `track.pasteAutomationSelected` and `track.pasteAutomationSelectedParameters` (Paste
  ...). They send `automation.copy` and `automation.paste` with the selected tracks or lanes; the engine takes the
  locators. Those of Selected Tracks wait for selected tracks, those of Selected Parameters for selected automation
  tracks, and the Paste commands also for copied automation: the track list follows `automation.copied` and
  `project.reset` (`TrackList::automationCopied()`). A new project clears the selected automation tracks.

## Not yet

Pasting one parameter's automation onto another parameter; copied points can go onto another one
([automation-tracks.md](automation-tracks.md)). The automation panel's Automation Functions menu runs the
copy and paste commands here (p. 889, [automation-panel.md](automation-panel.md)).

## Checks

- `tests/automation_tests.cpp`: copying selected tracks and pasting them onto tracks with other parameter sets (a
  plugin in the same slot and another plugin in the next, a MIDI track that takes only the MIDI controller), replacing
  the automation in the range, one undo step; a shorter and a longer range; one parameter onto the lanes of the same
  parameter, one copied track onto several tracks; all tracks onto all tracks; pasting a VCA fader's volume and
  finding nothing to paste after a new project; selected tracks without automation that keep the paste's order, and
  `automation.copied`; pasting onto targets, which adds a lane only for a parameter the copy has, beside lanes in one
  undo step, and changes nothing otherwise; the checks.
- `tests/automationtracks_tests.cpp`: selecting automation tracks with clicks and Ctrl, the track list's copy and
  paste commands for selected parameters and selected tracks, when they are enabled, and a new project that has
  nothing copied and no selected automation tracks; pasting onto an unadded automation track, which adds its lane in
  the paste's one undo step, whose undo leaves the automation track unadded, and a paste onto one that pastes nothing,
  as the copy lacks its parameter or the locator range is empty, which leaves it unadded without an undo step.
