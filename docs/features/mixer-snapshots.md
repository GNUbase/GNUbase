# Mixer snapshots

Saved states of the mixer's settings that a mix can go back to, to compare versions of it (#542, reference manual
pp. 444, 451-454). The mixer itself is in [mixer-window.md](mixer-window.md), the settings a snapshot keeps in
[mixer.md](mixer.md) and [busses.md](busses.md).

## In the engine

- **What a snapshot keeps** (`MixerSnapshot` and `SnapshotChannel` in `src/engine/document/document.h`,
  `Project::mixerSnapshots`): a name, notes, and the settings of the audio-related channels (p. 451): of each channel
  with audio its fader, pan (the panner, its positions and pan bypass), pre section (filters, gain and phase),
  equalizer, strip modules, sends and inserts (the plugins with their settings and `preFaderSlots`); of each VCA channel
  its fader; of each bus its fader, pre section, equalizer and strip modules, and a top-level bus's inserts. MIDI
  channels and automation are not in snapshots.
- **Commands** (`src/engine/document/mixersnapshots.cpp`), numbered from 1 in the order the snapshots were saved:
  - `mixer.snapshots` lists them with their names and notes.
  - `mixer.snapshotAutomation` says, read-only, which of a snapshot's recalled channels contain automation data
    (`automation`), with `channels` to limit the answer to those (Selected Channels only): a recall to one of them
    warns before it might delete plug-in automation (pp. 452-454).
  - `mixer.saveSnapshot` (Save Mixer Snapshot) saves the settings as they are now, up to 10 snapshots, called
    Snapshot N unless named.
    Hosted plugins are asked for their state, so what was changed in their editors is saved too (#3038).
  - `mixer.updateSnapshot` (Update Selected Snapshot) saves them again into a snapshot, keeping its name and notes.
  - `mixer.setSnapshot` renames a snapshot or changes its notes (pp. 451, 453).
  - `mixer.recallSnapshot` gives the channels and busses what the snapshot saved. The recall settings (p. 454) are its
    parameters: `pre`, `inserts`, `eq`, `strip`, `sends`, `pan` and `volume`, all on by default, and `channels`, the
    channels and busses to recall when only the selected ones are (Selected Channels only). Channels and busses added
    after the save stay as they are; those removed since are left out. A channel whose inserts are as saved keeps
    them, so their plugins keep their automation. So does one where only the settings of hosted plugins differ: these
    get the saved state and values (#3038), as their state changes with everything that automation plays and that is
    turned in their editors. Other inserts are replaced by copies of the saved ones, as
    `channel.pasteSettings` does, and the automation of the plugins they had goes. A send keeps its destination only
    while the channel may still send there, and faders and send levels stay below the project's maximum volume. The
    result also has `automation`, of the recalled channels the ones that contain automation data (a lane with points
    on their track), read before the recall changes or deletes any of it: snapshots don't save automation, so a recall
    to one of them warns (pp. 452-453).
- A recall is one undo step (p. 444) and emits `channel.changed`, `bus.volume.changed`, `bus.sections.changed`, the
  plugin events and `mixer.snapshotRecalled` with the snapshot, its name, the recalled channels and busses and those of
  them with automation data. The snapshots themselves are settings saved with the project (`mixerSnapshots`), like the
  mixers' views: saving, updating and renaming one is no undo step, and undo leaves them as they are. Those emit
  `mixer.snapshots.changed` with the list. Updating or setting a snapshot to what it already has changes nothing: no
  event, and the project's revision stays (#1258). Files from before snapshots have none.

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
  Channel Strip, Sends, Pan, Volume, Selected Channels only, which recalls only the mixer's selected channels
  (`channels`), and Warn Before Deleting Plug-in Automation, which asks before a recall to a channel with automation
  data. They are the user setting `mixer.snapshotRecall`, which every mixer of the app shares and which
  lasts across projects and restarts: the app reads it when it starts and follows `settings.changed`, and the
  dialog's OK writes it with `settings.set`.
- **The recall's message and warning** (pp. 452-454): a `mixer.snapshotRecalled` shows in each open mixer a
  notification over its top right corner, "Recalled <name>". The UI's recalls (the Snapshot Functions menu, the
  Snapshots tab's Recall Snapshot x and the Recall Snapshot key commands) go through `app::AppUi::recallSnapshot`:
  while Warn Before Deleting Plug-in Automation is on and `mixer.snapshotAutomation` names a recalled channel, it
  first opens the warning (`resources/ui/mixer-snapshot-warning.rml`) that plug-in automation might be deleted, with
  Recall and Cancel, and sends `mixer.recallSnapshot` only for Recall; Cancel leaves everything as it is. A recall
  through MCP or Lua runs at once, without the dialog.
- **Key commands** (pp. 451-453): Save Mixer Snapshot (`mixer.saveSnapshot`) is in the key commands registry, and
  Recall Snapshot 1 to 10 are UI commands of the app (`mixer.recallSnapshot1` to `mixer.recallSnapshot10`), which
  recall as the window's mixer does (its selected channels for Selected Channels only), else another open mixer;
  none has default keys ([key-commands.md](key-commands.md)).

## Checks

`tests/mixersnapshots_tests.cpp`: a recall gives the channels with audio, a VCA fader and a bus their saved fader, pan,
pre gain, equalizer, send, inserts and `preFaderSlots`, leaves MIDI channels alone, and is one undo step; inserts as
saved keep their ids; the recall settings and `channels` limit what is recalled, and channels added or removed since are
left alone; snapshots are named, renamed, given notes and updated, not as undo steps, at most ten, and saved and loaded
with the project; updating or setting a snapshot to what it already has changes nothing, leaving the revision, the
history and the events alone; a recall returns and announces (`mixer.snapshotRecalled`) the recalled channels that have
automation data, a fader and a plug-in lane counting and a lane without points not, `mixer.snapshotAutomation` answers
the same without recalling and leaves the lanes in place, and the recall settings are the user setting
`mixer.snapshotRecall`, with its defaults, bad values refused, and kept across a restart on the same settings folder.
`tests/mixersnapshots_ui_tests.cpp` drives a mixer window: the toolbar saves a snapshot, the Snapshot
Functions menu updates and recalls it as one undo step, and Save Mixer Snapshot is disabled at ten; the Snapshots tab
lists, selects and renames snapshots (Enter, Escape, a click elsewhere), keeps typed notes, updates the snapshot a
right click selected and recalls the selected one, and has the context menu in a window of its own too; the recall
settings dialog leaves the faders alone and recalls only the selected channel, and mixer window 2 shows the same
settings; a menu recall with Warn Before Deleting Plug-in Automation on opens the warning while the channel is still
unchanged, Cancel recalls nothing and shows no message, Recall recalls and shows the "Recalled" message, the
Recall Snapshot 1 key command asks first too, a recall through the engine API opens no dialog, the dialog's option
turns the warning off and reaches `mixer.snapshotRecall`, and the next recall warns no more (each of the last two of
a renamed snapshot, so that its message is new).
`tests/keycommandsdialog_tests.cpp` checks Save Mixer Snapshot is listed among the commands a key can run. The snapshot
buttons, Snapshot Functions menu, Snapshots tab and recalled message take their text from the string table
(`snapshot.*`), with snapshot names as user data, and `tests/mixerwindow_tests.cpp` audits the buttons, menu and tab in
pseudo mode.
