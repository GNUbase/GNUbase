# Mixer snapshots

Saved states of the mixer's settings that a mix can go back to, to compare versions of it (#542, reference manual
pp. 444, 451-454). The mixer itself is in [mixer-window.md](mixer-window.md), the settings a snapshot keeps in
[mixer.md](mixer.md) and [busses.md](busses.md).

## In the engine

- **What a snapshot keeps** (`MixerSnapshot` and `SnapshotChannel` in `src/engine/document/document.h`,
  `Project::mixerSnapshots`): a name, notes, and the settings of the audio-related channels (p. 451): of each channel
  with audio its fader, pan (the panner, its positions and pan bypass), pre section (filters, gain and phase),
  equalizer, strip modules, sends and inserts (the plugins with their settings); of each VCA channel its fader; of
  each bus its fader, pre section, equalizer and strip modules. MIDI channels and automation are not in snapshots.
- **Commands** (`src/engine/document/mixersnapshots.cpp`), numbered from 1 in the order the snapshots were saved:
  - `mixer.snapshots` lists them with their names and notes.
  - `mixer.saveSnapshot` (Save Mixer Snapshot) saves the settings as they are now, up to 10 snapshots, called
    Snapshot N unless named.
  - `mixer.updateSnapshot` (Update Selected Snapshot) saves them again into a snapshot, keeping its name and notes.
  - `mixer.setSnapshot` renames a snapshot or changes its notes (pp. 451, 453).
  - `mixer.recallSnapshot` gives the channels and busses what the snapshot saved. The recall settings (p. 454) are its
    parameters: `pre`, `inserts`, `eq`, `strip`, `sends`, `pan` and `volume`, all on by default, and `channels`, the
    channels and busses to recall when only the selected ones are (Selected Channels only). Channels and busses added
    after the save stay as they are; those removed since are left out. A channel whose inserts are as saved keeps
    them, so their plugins keep their automation; other inserts are replaced by copies of the saved ones, as
    `channel.pasteSettings` does, and the automation of the plugins they had goes. A send keeps its destination only
    while the channel may still send there, and faders and send levels stay below the project's maximum volume.
- A recall is one undo step (p. 444) and emits `channel.changed`, `bus.volume.changed`, `bus.sections.changed` and the
  plugin events. The snapshots themselves are settings saved with the project (`mixerSnapshots`), like the mixers'
  views: saving, updating and renaming one is no undo step, and undo leaves them as they are. Those emit
  `mixer.snapshots.changed` with the list. Files from before snapshots have none.

## In the mixer

`ui::MixerSnapshots` (`src/ui/mixersnapshots.h`), which the lower zone's mixer and each mixer window have, follows
`mixer.snapshots.changed` and sends the commands above:

- **Toolbar** (pp. 451-453): Save Mixer Snapshot (`#mixer-save-snapshot`) saves one, which becomes the selected
  snapshot; at ten snapshots it is disabled, and Update Selected Snapshot replaces one. Snapshot Functions (`#mixer-snapshot-functions`, menu `#mixer-snapshot-menu`) has Update Selected
  Snapshot: <name>, the snapshots (a click recalls one) and Mixer Snapshot Recall Settings.
- **Snapshots tab** (pp. 444, 451-453), in a mixer window's left zone (panels `mixer1Snapshots` to `mixer4Snapshots`):
  Recall Snapshot x (`#mixer-snapshot-recall`) recalls the selected snapshot; the list (`.mixer-snapshots`, a
  `listitem` per snapshot with its number in `value`) selects one, a double click on it renames it (Enter or leaving
  the field keeps the name, Escape doesn't), and a right click selects one and opens the Snapshot Functions menu, also
  with the tab in a window of its own. Snapshot Notes
  (`.mixer-snapshot-notes`) shows the selected snapshot's notes; what is typed is sent when the field loses the focus.
- **Recall settings** (pp. 453-454): the dialog `resources/ui/mixer-snapshot-recall.rml` with Pre, Inserts, EQ,
  Channel Strip, Sends, Pan, Volume and Selected Channels only, which recalls only the mixer's selected channels
  (`channels`). The app keeps them for every mixer until it quits.

## Not yet

Warn Before Deleting Plug-in Automation and the warning when a recalled channel has automation, the message that a
snapshot was recalled, the key commands for Save Mixer Snapshot and Recall Snapshot x (pp. 451-453), and keeping the
recall settings as a user setting.

## Checks

`tests/mixersnapshots_tests.cpp`: a recall gives the channels with audio, a VCA fader and a bus their saved fader, pan,
pre gain, equalizer, send and inserts, leaves MIDI channels alone, and is one undo step; inserts as saved keep their
ids; the recall settings and `channels` limit what is recalled, and channels added or removed since are left alone;
snapshots are named, renamed, given notes and updated, not as undo steps, at most ten, and saved and loaded with the
project. `tests/mixersnapshots_ui_tests.cpp` drives a mixer window: the toolbar saves a snapshot, the Snapshot
Functions menu updates and recalls it as one undo step, and Save Mixer Snapshot is disabled at ten; the Snapshots tab
lists, selects and renames snapshots (Enter, Escape, a click elsewhere), keeps typed notes, updates the snapshot a
right click selected and recalls the selected one, and has the context menu in a window of its own too; the recall
settings dialog leaves the faders alone and recalls only the selected channel, and mixer window 2 shows the same
settings.
