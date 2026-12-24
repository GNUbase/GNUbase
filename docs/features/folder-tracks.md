# Folder tracks

Folder tracks hold other tracks, folders too, and can sum their audio in a group channel of their own (#82, reference
manual pp. 160–161, 221–226). Adding, nesting, moving and folding folders is in [add-track.md](add-track.md) and
[track-list.md](track-list.md); this file has what folders do with the tracks inside them.

## In the engine

- **Where the tracks inside play** (p. 222). The audio of a track in a folder goes to the group channel of the
  nearest folder around it that has one, or to the main mix if none has (the *folder output*). A folder with a group
  channel inside another one plays through the outer one's; the tracks inside it stay with it. A MIDI track's output
  is its instrument and doesn't follow folders.
- **Which channels follow** (p. 222: a track routed by hand stays in the folder). When a track's folder output
  changes, by a move or a group channel going on or off, its channel is routed to the new folder output only if it
  played through the old one. A channel routed elsewhere by hand, or disconnected (output 0), keeps its routing, so
  a hand-made route is never lost, also when the track leaves the folder. The manual's "all enclosed tracks" is read
  as all that follow the folder. A route that would make a loop is left as it was too.
- **Moving** (`track.move`, and `track.add` with `tracks`): where a moved track's folder output changes, its channel
  and those of the tracks inside it that follow are routed to the new one: into a folder with a group channel they
  play through it, out of it through the next group channel up, or the main mix. The move and the routing are one
  undo step. `track.add` refuses a track listed twice in `tracks`.
- **Turning the group channel on and off** (p. 224): `track.set` `groupChannel`. On, the folder gets a stereo channel
  on its own folder output, and the tracks inside that follow play through it. Off, the channel goes with its
  automation lanes, the tracks inside that played through it play through their new folder output, and channels
  routed to it from outside are disconnected. Turning it on or off again changes nothing and adds no undo step.
  `track.add` `groupChannel` adds a folder with one, as before.
- **Move Selected Tracks to New Folder** (p. 223): `track.add` with `type` folder and `tracks` adds the folder at
  `parent` and `index` and moves the tracks into it, in that order, all in one undo step; with `groupChannel` they
  play through the new group channel.
- **Folder colors** (p. 221): with the user setting `editing.applyFolderColor` (off by default), a folder's new color
  goes to every track inside it, and tracks moved into a folder with a color, or added to it without one of their
  own, take its color.
- **Group Editing mode** (pp. 196, 274): `track.set` `groupEditing` turns it on or off for a folder (refused for
  other tracks), one undo step, saved with the project in `gnubase.json`. The engine only keeps it; the project window
  selects with it (below).
- **Mute and solo of a folder without a group channel** (p. 221, #2726): `track.set` `mute` and `solo`, for folders
  that have no group channel (a folder with one uses its channel's buttons, `channel.set`). `Track::mute` and
  `Track::solo` are document state: undo steps, saved in `toJson(Track)` and so in the DAWproject container's extra
  entry (DAWproject has no mute for a track without a channel). `markSilent` (`rendersnapshot.cpp`) treats every track
  inside the folder, nested folders and their group channels included, as muted while the folder is, and as soloed
  while it is, so the usual solo rules apply: the tracks inside and what they play through stay heard, other soloed
  channels are heard too, solo defeat keeps a channel heard, and a muted track inside stays silent. The tracks' own
  buttons don't change, and a muted folder wins over the mute lanes of the tracks inside it, a nested folder's group
  channel's too: they are left out of the render snapshot, since a folder without a group channel has no automation
  that could override its button. A soloed folder with no track inside it solos nothing. Turning the group channel on
  gives the folder's mute and solo to the channel, turning it off takes them back. `channel.set` with `solo` and
  `exclusive` and `channel.deactivateAll` (state `mute` or `solo`, which also returns the `tracks` it changed) reset
  the folders' too. Renders in place take what plays without solo, folders' solo included.
- **Events:** `channel.added` and `channel.removed` for the group channel, `channel.changed` for each rerouted
  channel, `track.changed` for recolored tracks, besides `track.moved` and `track.changed`.
- **DAWproject:** a folder is a track with child tracks; one with a group channel has a channel that the tracks
  inside are routed to, as before (`dawproject.cpp`).
- **Hitpoint division:** `track.divideAtHitpoints` slices the audio events in a folder with Group Editing enabled,
  including nested folders, at shared cutting positions in one undo step. See [hitpoints.md](hitpoints.md).

## In the UI

- **Context menu of the track list:** Enable Group Channel and Disable Group Channel for the selected folders
  (`track.enableSelectedGroupChannels`, `track.disableSelectedGroupChannels`, one `history.transaction`), disabled
  unless a selected folder lacks or has a group channel, and Show
  Data on Folder Tracks: Always Show Data, Never Show Data and Hide Data When Expanded, menu items that set the user
  setting `ui.folderData` with `settings.set`.
- **Project > Track Folding:** Move Selected Tracks to New Folder and Move Selected Tracks to New Folder with Group
  Channel (`track.moveSelectedToNewFolder`, `track.moveSelectedToNewFolderWithGroupChannel`): one `track.add` with
  the selected tracks, without those inside selected folders and marker tracks, at the place of the first of them.
- **Data blocks** (p. 226): a folder's lane in the event display shows the events and parts of every track inside
  it as blocks (`event-lanes.folder-data`, under the events; `EventDisplay::folderData`), always, never, or only while
  the folder is folded, by `ui.folderData`.
- **Folder parts** (p. 251, #2910): the blocks joined where they touch or overlap (`EventDisplay::folderParts`;
  `track.folderParts` lists them for other clients) are edited as one with the object selection tool, on folded and
  unfolded folders, nested ones too. A press on one selects the events and parts it contains, also those on tracks that
  a folded folder hides, so that every edit of the selection edits all of it with the usual `event.*` commands, one undo
  step: moving, copying, deleting, splitting, muting, duplicating and so on. The folder part shows selected while all it
  contains is, and follows a drag; while only some of it is, the folder's lane shows the selected events that a folded
  folder hides. A drag moves the contents in time, not onto other tracks. Its lower corners resize every event in it by
  as much, as a selection of several events does. Slip Event Content (Ctrl or Cmd, Alt and a drag) slips every event
  in it. The groups of its events ([parts-and-events.md](parts-and-events.md)) are selected with it. The split, mute,
  erase and color tools and Alt and a click take it whole; the mute tool unmutes it when all of it is muted. The range
  selection tool's double click selects its range. Clicking an empty spot, rectangles, Select All and the other select
  commands treat it as its contents. A double click opens the editors for the contents: the MIDI parts in one editor,
  or without any the audio parts, and the first audio event in the sample editor. While `ui.folderData` shows no data,
  there are none.
- A folder with a group channel shows the track controls of its channel (mute, solo and read), as a group track does.
  Write Automation is not among a folder's default controls, since a folder without a group channel can't write, but a
  folder with one can add `write` to its `ui.trackControls`.
- A folder without a group channel shows Mute and Solo, with the same look as the other tracks' (`ui.trackControls`:
  they always show), which send `track.set`; Ctrl, Alt and click and hold on S do nothing more there (no exclusive
  solo, no solo defeat).
- **Group Editing** (`[control=groupEditing]`, `.checked` while on, p. 196): a folder's track control, with or
  without a group channel, in `ui.trackControls`' default folder controls and the track controls settings dialog. While
  it is on, the event display (`EventDisplay::select`) selects with an event or part on a track inside the folder,
  nested folders included, those on the folder's other tracks with the same start and end and on the same lane of
  their track, the playback priority where events overlap (p. 274), and a selection range on one of its tracks is on
  all of them (`EventDisplay::setRange`). The outermost folder with Group Editing on decides. Ctrl and a click on a
  selected event of a group takes the whole group out of the selection (#1668). The quantize panel's
  commands for several audio tracks then take the edit group, as pp. 370-372 and 378 start from it. The reference
  manual also groups them for editing for as long as they are selected; here selecting them is all, and editing the
  selection edits them all as it edits any selection.

## Not yet

Event details instead of data blocks on folders, and automation instead of data on folders with a group channel (p.
222); folder parts with the glue tool and repeating them with the handle; phase-coherent warping of the edit group (p.
196); the modified folder icon; the folder's channel in the mixer, and moving channels into folders there; Deep Track
Folding; and a folder's data blocks following the drag of part of their events (they move on the drop).

## Checks

- `tests/hitpoints_tests.cpp` checks recursive folder division and undo/redo; `tests/mainmenu_tests.cpp` drives its
  Audio > Hitpoints entry, as described in [hitpoints.md](hitpoints.md).
- `tests/document_tests.cpp`: moving tracks into and out of folders with and without a group channel, nested ones,
  MIDI tracks and undo; turning a group channel on and off, with nested folders, automation and outside routes;
  channels routed by hand and disconnected ones keeping their routing; `track.add` with `tracks`, refusing marker
  tracks and duplicates; folder colors with and without `editing.applyFolderColor`, nested and null.
- `tests/document_tests.cpp` also: a folder's mute and solo silence and keep the tracks inside it, nested ones too,
  with other soloed channels, solo defeat and a muted track inside, exclusive solo and Deactivate All, the move to the
  group channel and back, refusals and undo and redo; `tests/dawproject_tests.cpp` saves and loads them.
- A folder's own mute and solo count for the Deactivate All buttons and the project rules (#2745): the buttons of the
  mixer's toolbar and of the project window's toolbar are `.checked` while a folder without a group channel is muted or
  soloed (`ui::anyChannelHas` looks at the tracks' `mute` and `solo` too, and both follow the project read that every
  `track.set` and `channel.deactivateAll` step causes); the rule property `isMuted` finds a muted folder, and the Mute
  and Solo track operations of `project.applyRules` switch the folder's own buttons with `track.set` (on, off or
  toggle). `tests/foldermutesolo_ui_tests.cpp` checks both toolbars, undo and redo and the clicks;
  `tests/projectrules_tests.cpp` the rules.
- `tests/tracklist_tests.cpp` drives the project window with `ui::Automation`: Move Selected Tracks to New Folder,
  with and without a group channel, the context menu's Enable and Disable Group Channel, disabled while they have
  nothing to do, and the data blocks by `ui.folderData` while the folder is folded and unfolded.
- `tests/audioquantize_tests.cpp` sets Group Editing with undo, redo, a save and a load, and refuses it for an audio
  track; `tests/audioquantize_ui_tests.cpp` turns it on and off with the folder's button and selects events and a
  range of the folder's tracks with it; `tests/eventediting_tests.cpp` selects MIDI and audio parts with it, not one on
  another lane, by the outermost folder with it, and takes a group out with Ctrl and a click.
- `tests/eventediting_tests.cpp`, folder parts, on a folded and an unfolded folder with another one inside it: selecting
  with clicks, Ctrl and a rectangle, moving, copying, resizing and deleting in one undo step each, with the other events
  left alone; the split, mute and erase tools and Alt and a click; a double click opening the contents; the color tool,
  the eraser with Delete Later Events, a right click and the range selection tool's double click; Invert Phase, Snap
  Point to Cursor and Dissolve Part; the selected events that show on a folded folder's lane; Group Editing with a
  folded folder in the group; Select All, unfolding with a selection and `ui.folderData` never; and `track.folderParts`
  listing the same.
