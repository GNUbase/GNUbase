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

## Not yet

The mixer's side: the Snapshots tab in the left zone (the list, double-click to rename, the notes, Recall Snapshot),
the toolbar's Save Mixer Snapshot button and Snapshot Functions menu, the recall settings dialog with Warn Before
Deleting Plug-in Automation, the warning when a recalled channel has automation, the message that a snapshot was
recalled, and the key commands for Save Mixer Snapshot and Recall Snapshot x (pp. 444, 451-454).

## Checks

`tests/mixersnapshots_tests.cpp`: a recall gives the channels with audio, a VCA fader and a bus their saved fader, pan,
pre gain, equalizer, send and inserts, leaves MIDI channels alone, and is one undo step; inserts as saved keep their
ids; the recall settings and `channels` limit what is recalled, and channels added or removed since are left alone;
snapshots are named, renamed, given notes and updated, not as undo steps, at most ten, and saved and loaded with the
project.
