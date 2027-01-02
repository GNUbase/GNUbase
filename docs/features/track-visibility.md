# Track visibility

The project window's track visibility (#166, reference manual pp. 58, 80–82, 442, 455): the Visibility tab's Track
page, which shows and hides tracks in the track list, the Track Visibility Configurations on the toolbar, and the
mixers whose channel visibility follows the tracks'.

## In the engine

`trackVisibility.get` and `trackVisibility.set` (`src/engine/document/trackvisibility.h`) keep
`Project::trackVisibility`:

- `hidden`: the tracks the project window hides, by id, sorted. Any track type; a folder in the list hides the tracks
  inside it too, nested ones included, and they are in the list, so what `trackVisibility.get` returns holds them all.
  The project keeps the folder without them (`withoutInside`) and adds them where the list is read (`withInside`,
  `hiddenTracks`): a track that joins a hidden folder later, by `track.add`, `track.move` or an undo step, is in the
  list right away, and in the configurations with the folder too, and one that leaves the folder leaves them, unless it
  was hidden on its own before (#1533). After every edit and undo step, `trackVisibility.changed` goes out when what
  `trackVisibility.get` returns changed, as when a hidden track goes, and the mixers that follow sync, hiding the
  channel of a track that joined a hidden folder or a group channel a hidden folder gets (`followTrackFolders`, #1475,
  #1539). A transaction whose track edits change what the visibility it left hides announces it once, with what it left,
  however many `trackVisibility.set` and `mixer.set` (on the lower zone's mixer or the synced mixer window, when it
  changes the hidden tracks) it has (#1622, #1759, #1809); otherwise each of them announces it on its own, and the
  track edits don't: a `track.add` into a hidden folder followed by two `trackVisibility.set`, the last showing every
  track, announces it twice. Hidden tracks play as usual. `Project::trackVisibility` itself, and `trackVisibility` in
  `project.get`, hold the stored form, the folder without the tracks it hides: readers go through `hiddenTracks` or
  `trackVisibility.get`, which add them.
- `hiddenTypes`: the track types the track list hides (Set Track Type Filter, pp. 58, 67-68), sorted, as `track.add`
  names them: `audio`, `midi`, `marker` and so on. A filter of its own, which no configuration holds, which isn't an
  undo step and which the mixers that follow the tracks don't take: only the track list and the event display hide
  those tracks. An unknown name is refused, and a file's unknown names, and one twice, are dropped.
- `trackVisibility.showTracksWithData` (`range`: `all`, `cursor` or `locators`, p. 67) is the agent that hides the
  tracks without audio events, audio parts, MIDI parts, video events or markers in the range, and the folders around
  the tracks that have them; a marker track counts with its markers, a video track with its video events. A position
  marker counts as one sample long, so a track shows when the project cursor or one of the left and right locators sits
  exactly on its marker. The tracks that hold the project's own events — the chord, tempo, signature, transpose and
  arranger ones — hold none of a track's own: every track follows them, so they count as without data and hide with the
  other empty ones. It is a visibility change as `set` makes one.
- `trackVisibility.undoVisibility` and `trackVisibility.redoVisibility` (Undo and Redo Visibility Change, pp. 456-457):
  the visibility goes back to the one before the last change, or forward to the one it last undid, up to 10 changes
  back. A visibility change is a `set` that changes `hidden` or `hiddenTypes` and a `showTracksWithData`; the
  configurations and the sync are settings that stay, as the mixers' zoom does, and a new change drops what was undone.
  Each step emits `trackVisibility.changed`, and `mixer.changed` for the mixers that follow, which is a visibility
  change of those mixers' own; the history isn't kept in the file. With nothing to undo or redo, the project doesn't
  count as modified and no event goes out.
- `sync`: the mixer window (`window1` to `window4`) whose channel visibility follows the tracks', or empty (Sync
  Visibility of Project and Mixer, p. 82): one window at a time. The lower zone's mixer (`lower`) always follows
  (p. 81).
- `configurations` and `configuration`: the track visibility configurations, each a name and its hidden tracks, and the
  active one's name; `modified` (read only) says whether the hidden tracks differ from it, which the toolbar shows with
  an asterisk. `configurations` replaces the list (Add, Update, Rename, Delete and reorder are all that);
  `configuration` makes one active and, without `hidden`, hides its tracks, with those inside its folders now, also in
  a transaction after a `track.add` or `track.move` (#1539); `configurationPosition` does the same for the position of
  the configuration in the list, counted from 1, which the key commands for the first eight configurations send and
  Move Configuration to Position changes (p. 455). Folders are kept as in `hidden`: a track hidden on its own
  inside a hidden folder stays in the configuration when it leaves the folder. Which tracks are hidden on their own
  comes from the configuration of the same name. The one new name in a list without the active one is its rename, as
  Rename Configuration sends it, and takes them from the active one; of several new names, none does (#1694). Any
  other new name takes them from `hidden` when given the tracks hidden now, as Add Configuration sends it, and keeps
  folders only otherwise. The active one given the tracks hidden now, in a call that doesn't make another one active,
  as Update Configuration sends it, takes them from `hidden` too. Add Configuration also sends the active one,
  unchanged, which keeps its own then: a track it hides only with its folder still leaves it with the folder, though
  `hidden` holds it on its own (#1622, #1694). A configuration keeps the ids of removed tracks, applied too, so
  undoing the removal brings the track back into it, hidden: after undo and redo steps, `trackVisibility.changed` goes
  out when what `trackVisibility.get` returns changed, and the mixers that follow sync in any case (#1475, #1622).

**Following the mixers.** In a mixer that follows, a track's channel is hidden while the track is (`syncMixers`), and
`mixer.set` on such a mixer hides and shows the tracks of its track channels (`followMixer`, called from `mixer.set` in
`mixerviews.cpp`), which the other mixer that follows takes too. Hiding a folder's group channel there hides the tracks
inside the folder with it, and while a folder is hidden, an inside track's channel shown there hides again (#906).
Showing a hidden folder's group channel again shows the tracks inside it, though their channels are still hidden there,
as the folder hid them (#1366). Busses aren't tracks: each mixer keeps its own busses' visibility, and tracks without a
channel (marker, ruler, tempo, signature tracks, folders without a group channel) keep theirs. Turning the sync on gives
the window the tracks' visibility. Every change emits `trackVisibility.changed`, and `mixer.changed` for each mixer view
that changed.

Like the mixer views, it is a setting, not an undo step, saved with the project in GNUbase's extra entry
(`trackVisibility` in `project.get`), empty for files from before. Tracks that are gone are left out of what
`trackVisibility.get` returns, and refused by `trackVisibility.set`; names of configurations are unique and not empty. A
set that gives the visibility the project has changes nothing: no event, the project's revision stays and it doesn't
count as modified (#1258). A loaded project's values are checked the same way (`sanitizeTrackVisibility`): an unknown
`sync`, a configuration name that is empty or there twice, an active name that isn't there and ids that aren't tracks
are dropped, and hidden folders hide the tracks inside them (#906); the mixers that follow then hide those tracks'
channels, and a mixer without a view gets one only for channels to hide (#1366). Files saved before #1533 hold the
tracks inside hidden folders in `hidden` and in the configurations, as tracks hidden on their own, which is how they
load: such a track stays hidden when it leaves the folder, as it did when the file was saved, until the folder is shown
and hidden again (#1622).

## The UI

`ui::TrackVisibility` (`src/ui/trackvisibility.h`) is one more client of the engine: it reads the tracks with
`project.get` after every undo step and the visibility with `trackVisibility.get`, follows `trackVisibility.changed`
and sends `trackVisibility.set`.

```
#track-type-filter                        the track list's global controls, an icon-only button: .checked while a type
                                          is hidden; menu #track-type-filter-menu,
                                          menuitem[type=toggle][track-type=<type>] per type the project has, checked
                                          while that type shows
#track-visibility-agents                  the same, an icon-only button: menu #track-visibility-agents-menu,
                                          menuitem[agent=showAll|showSelected|hideSelected|data-all|
                                          data-cursor|data-locators|undo|redo]
#visible-track-count                      how many tracks the list shows of all of them, "4 of 6"
#track-visibility-configurations          toolbar: the active configuration, " *" while modified;
                                          "Configurations" for none
#track-visibility-configurations-menu     menuitem[visibility-configuration=add|update|rename|delete],
                                          Move Configuration to Position with
                                          menuitem[configuration-position=<n>], then menuitem[configuration=<name>]
.visibility-page[page=track]              the Visibility tab's Track page; .hidden while the other one shows
  #track-visibility-sync                  Sync Visibility of Project and Mixer: On/Off, .checked while on; menu #track-visibility-sync-menu
  .track-visibility-list
    button.track-visibility-item[track][level]   .checked while the track shows; a .track-visibility-indent sizes its indent
.visibility-page[page=editor]             the Editor page: the lower zone editor's visibility (midi-editors.md)
.visibility-tabs > button.visibility-tab[page]   .checked for the page that shows
```

- **Visibility tab** (pp. 80–82): the project window's Visibility panel in the left zone has the pages Track and
  Editor, with their tabs at the bottom. A click on a track's check hides it with the tracks inside it, or shows it
  with them and the folders around it; Shift-click shows only that track. Tracks indent by their level in folders,
  however deep: the code sizes each `.track-visibility-indent` from the level, as the tree views do (#906). The =
  button's menu has Sync Project and Mixer 1 to 4; the checked one again switches the sync off.
- **Track list**: `ui::TrackList` follows `trackVisibility.changed` too. Rows of hidden tracks get the state class
  `.filtered`, which the style sheet hides, and so do the rows of a type the track type filter hides, and the event
  display leaves their lanes out (`EventDisplay::setHiddenTracks`), like folded folders' tracks; Up and Down skip them.
- **The global track controls** (pp. 58, 67-68) are `ui::TrackVisibility`'s as well: #track-type-filter, an icon-only
  button with its tooltip as the two beside it, opens the track type filter, a check per track type the project has, in
  the track list's order, each named as the Add Track dialog names the type ("MIDI", "Rack Instrument") rather than
  with the `trackType.*` words the import dialog uses in a sentence; unchecking one hides its tracks at once and leaves
  the check, and the button's `.checked`, until it is checked again. A Ctrl-click on the button sends an empty
  `hiddenTypes`, which clears the whole filter, and Cmd-click does on macOS, as the editors' keys do.
  #track-visibility-agents, icon-only too, has Show All Tracks, Show Only Selected Tracks and Hide Selected Tracks,
  which work on `ui::TrackList::selection` and do nothing without one, the three Show Tracks with Data agents, which
  send `trackVisibility.showTracksWithData`, and Undo and Redo Visibility Change, which send
  `trackVisibility.undoVisibility` and `trackVisibility.redoVisibility` (pp. 456-457). #visible-track-count shows the
  tracks the list shows of all of them, the ones the Visibility tab and the filter hide left out, and follows both; the
  two buttons take a button's room only, so that the count has room in a narrow track list too.
- **Move Configuration to Position** (p. 455) is in the configurations menu while an active configuration is among two
  or more: its positions are the list's, and a click moves the active one there and sends the list. The configurations
  at the first eight positions come as commands of the Key Commands dialog with no keys of their own
  (`trackVisibility.set` with `configurationPosition` 1 to 8), for the user to give some (p. 455): Mod+Alt with a digit
  types a character on German and other keyboards, where AltGr is Ctrl+Alt.
- **Mixer windows** (p. 442): the left zone's Visibility tab has Sync Visibility of Project and Mixer
  (`#mixer-visibility-sync`), checked while the track visibility syncs with that window; a click switches it on for
  that window or off. The lower zone's mixer simply follows.
- **Track Visibility Configurations** (pp. 58, 455): Add Configuration asks for a name
  (`resources/ui/visibility-configuration.rml`) and keeps the tracks hidden now under it, as the active one; Update
  Configuration takes the hidden tracks into the active one; Rename Configuration asks for its new name, and OK with the
  name left as it is changes nothing (#1759); Delete Configuration deletes it. A configuration chosen in the menu hides
  its tracks. OK in the dialog with a name that `trackVisibility.set` would refuse, one that is empty or taken, shows
  why in `#visibility-configuration-error` and keeps the dialog open (#906). The toolbar shows them where it has room
  for them ([docking.md](docking.md)).
- **After an undo step** the page reads the tracks (`project.get`) and the visibility (`trackVisibility.get`), which
  the engine answers on its own thread: a frame can take the first reply without the second, so what a click, an
  Update or a dialog sends leaves out the ids that aren't tracks anymore, which `trackVisibility.set` would refuse
  (#907).

## Not yet

The Zones tab (locking channels to the left and right of the fader section), selecting tracks in the Visibility tab
and Return, folding folders there, reordering tracks by dragging them there, the mixer windows' own channel
visibility configurations, and dividing the track list, whose upper part the sync leaves alone.

## Checks

- `tests/trackvisibility_tests.cpp`: hidden tracks sorted, refused for unknown ids, not undo steps, without tracks that
  are gone, saved and loaded with the configurations; a set that gives the visibility the project has changes nothing,
  leaving the revision, the history and the events alone; a hidden folder hiding the tracks inside it in the mixers that
  follow both ways, showing the folder's group channel again showing them, and configurations keeping them, with a track
  that joined the folder later, not modified then, a track that joins a hidden folder later by `track.add` or
  `track.move` hidden right away with its channel, also after a `mixer.set`, and an applied configuration keeping a
  removed track for undo, announced and with its channel hidden when the undo brings it back, and a track that an undo
  step puts back into a folder hidden since hidden with it (#1475); a track that leaves a hidden folder by `track.move`,
  undo or redo showing again and leaving a configuration that isn't active, one hidden on its own staying hidden
  (#1533); a hidden folder's new group channel hidden in the lower zone's mixer, a removed hidden track announced, and a
  configuration applied in a transaction after a `track.add` into its folder (#1539); a configuration added, updated or
  renamed keeping the tracks hidden on their own inside its folders, and a transaction announcing the visibility once
  (#1622); only the one new name that replaces the active one taking its tracks hidden on their own, the active one
  keeping its own when a configuration is added, and a file from before #1533 whose track inside a hidden folder stays
  hidden when it leaves the folder (#1694); a transaction announcing the visibility once only when its track edits
  change what it hides (#1759); the values from a file checked as the command checks them, the lower zone's mixer hiding
  the channels of the tracks that joined from their folders; the lower zone's mixer and the synced window following both
  ways, busses and tracks without a channel keeping their state, one window at a time; configurations added, applied,
  modified, updated, renamed and deleted, names checked, gone tracks left out; the track type filter hiding the types it
  names, sorted and once each, refused for a name that is no track type, not a project undo step and not the mixers'
  filter, saved with the project and checked as it loads; Undo and Redo Visibility Change taking the hidden tracks and
  the types back and forward through up to 10 changes, leaving the configurations and the sync, dropping what was
  undone, with nothing to do changing nothing, and the mixers that follow going along; the tracks with data agent
  showing the tracks with events, parts, video events or markers, at the project cursor and between the left and right
  locators with their folders, undoing each; and a configuration applied by its position, refused beyond the list, and
  moved.
- `tests/projectrules_tests.cpp`: the project rules' `isHidden` set for a track inside a hidden folder, and no longer
  once it left the folder (#1533, #1622).
- `tests/trackvisibility_ui_tests.cpp` drives the app with `ui::Automation`: the Track page's checks hiding tracks in
  the track list and the lower zone's mixer, a channel hidden there hiding its track, Shift-click, the Track and Editor
  tabs, the indents by folder level; the = menu syncing a mixer window, whose Visibility tab shows the link, hides
  tracks and switches it off; the toolbar's configurations menu adding through the dialog, which stays open for a name
  that is empty or taken and changes nothing for the name left as it is in Rename Configuration (#1759), showing the
  asterisk, updating, applying, renaming and deleting; the page keeping working after a hidden track is removed, also
  with a visibility from before the removal still in hand (#907), which an event stands in for, for the checks and for
  Update, Add, Rename and Delete Configuration (#1475); the track type filter above the track list unchecking a type,
  hiding its rows and counting them, its items named "Audio", "Instrument" and "MIDI" rather than "audio" and "midi",
  its button checked, and Ctrl-click clearing it; the agents hiding the tracks without data, undoing and redoing it,
  and hiding, showing and keeping only the selected tracks; and Move Configuration to Position, its submenu clicked on
  a position, moving a configuration, whose position a key command assigned to it then applies.
