# Lanes and comping

Showing a track's takes on lanes, bringing takes to the front and comping them (#99, reference manual pp. 225–228).
It builds on cycle recording ([cycle-recording.md](cycle-recording.md)), which puts each lap's take on a lane of its
own, and works the same on takes and overlapping events put on lanes by hand (`event.set` with `lane`).

## Engine

- **The stack.** Where audio events overlap on a track, one plays: the one in front. Each audio event has a place in
  its track's stack, `front` in `project.get` and the events' announcements: 0 orders it by its id, so the event
  added last is in front, as before; a number brings it before every event added until then. Events at the same
  place, the pieces of a split, are ordered by `rank`, higher in front, and then by id, as in files from before
  ranks (#1281). The render snapshot orders a track's events by place, rank and id (`stackKey` in `document.h`), and
  the playlist's front layer follows (`makePlaylist`). A split puts the piece after it at its event's place, ranked
  right after the event, so it is right in front of its event and behind whatever was in front of the event (#1189):
  splitting a take behind another doesn't bring half of it to the front, and a second split of a piece doesn't bring
  it in front of the piece after it where the two overlap. Only the pieces of the event get new ranks, so a split
  changes no other event, however many lie in front of it. A copy or a pasted event comes in front, as added last.
  Events copied, duplicated or pasted together, the events of a copied audio part and those of a duplicated track
  keep the order they were stacked in among them, and so do takes that `event.toFront` or `event.comp` bring to the
  front together. The project file keeps `front` and `rank` in GNUbase's entry; ids loaded go on after the highest
  one.
- **`event.toFront`** brings takes to the front, one undo step "To Front": an audio event gets a new place in front
  of every other, an audio part's events too, in the order they are stacked in. MIDI parts all play where they
  overlap (p. 226), so a MIDI take comes to the front unmuted, and the MIDI parts on its track's other lanes that it
  overlaps are muted, as a stacked recording leaves all but the last lap muted.
- **`event.toBack`** (p. 260, #2906) sends audio events, and an audio part's, behind every other event on their track,
  one undo step "To Back", in the order they are stacked in: they get the place (`front`) of the event furthest back
  and a `rank` below its own. MIDI parts all play where they overlap, so they stay as they are.
- **In the project window** Edit > Move and the context menu have Events to Front (`edit.toFront`, U) and Events to Back
  (`edit.toBack`) for the selected events (pp. 259-260). On events that overlap, the context menu also has a To Front
  submenu (pp. 225-226) that lists those at the mouse on the track by name, the one in front first; the one chosen
  comes to the front and is selected, in an edit group ([folder-tracks.md](folder-tracks.md)) with the corresponding
  takes of its other tracks (p. 275). A selected event shows as selected only where the track's lane shows it, so that
  one behind another doesn't look like the one that plays. Audio parts are drawn, picked and listed at the place of
  their event in front, muted ones behind the others, as they play nothing.
- **`event.comp`** is the comp tool's drag on a lane (p. 228): it splits every unlocked audio event, audio part and MIDI
  part on the track at the range's start and end (project samples), as `range.split` does, then brings what lies on the
  lane between them to the front, as `event.toFront` does; one undo step "Comp". Audio takes that go on in each other
  within the range, continuous in one clip and without a fade or any other difference between them, become one
  (`mergeTakes` in `eventedits.cpp`): those on the lane, and those on the other lanes if the lane's leave nothing of the
  range free, as then no other take plays than before. An audio part doesn't count for that, as the other lanes play
  where it has no event. So a wider comp glues the splits of the ones before (p. 229). A lane with nothing in the range
  is refused, so nothing is split. With `part` (an audio part on the track), only that part's events split and come to
  the front and the part stays whole (the comp tool in the audio part editor).
- **Sizing takes** (p. 229, #3371). `event.resize` with `takes` moves the named edge on every unlocked event and part on
  the track that starts and ends with a named one, whatever its lane, and across a split the facing edges of those right
  beside them, all to one place, so that a split moves without a gap or an overlap, and takes that went on in each other
  in their clip still do, whatever its sample rate. The edge stops at the next take, and a split inside the shortest
  take beside it. Audio takes still end where their clips do. `takes` sizes normally and leaves `zeroCrossing` out, as
  each take crosses zero elsewhere. `event.previewResize` takes it too.
- **Lane solo** (p. 227, #3371). `track.set` `soloLanes` are the lanes of an audio, instrument or MIDI track whose Solo
  is on, one undo step like the track's other settings and saved with it. While there are any, only what lies on them
  plays (`LaneSolo` in `rendersnapshot.cpp`): audio takes behind others too, and of the muted MIDI parts those that an
  unmuted one on another lane plays over, as bringing that one to the front muted them. The other tracks go on playing;
  the track's own Solo silences them. A soloed lane past the track's last one, which has no header, doesn't count.
  Mixdowns follow the solo, as they follow the channels'; Bounce Selection, Render in Place, Freeze and Clean Up Lanes
  don't, and a frozen track plays its freeze file. Clean Up Lanes takes the solo along where it closes lanes up, and
  the tracks that `track.fromLanes` makes have none.
- **Cleaning up** (p. 227, #2894). `track.cleanUpLanes` removes what other takes hide on the lanes of `tracks` and
  closes their empty lanes, one undo step "Clean Up Lanes" (`src/engine/document/lanes.cpp`). On an audio track that is
  what the playlist doesn't play: events hidden whole go, others are cut to what plays of them, crossfade tails
  included, and an audio part goes when all of its events are hidden. The events in a part count within its edges only:
  what lies past them hides nothing, and a part with nothing within them stays. A muted event, which plays nothing, is
  hidden where those in front of it cover it, or with `editing.treatMutedAudioLikeDeleted` on, where any event that
  plays does. The track plays the same, bit for bit: the cuts are tried on a copy of the project whose playlist is
  compared with the one before, and one that would change it stays out, such as one that cuts into a fade or, with auto
  fades on, makes a new event end that would get one. Events that play through the time stretcher are only removed, not
  cut, as the stretcher starts anew at a cut. On instrument and MIDI tracks unmuted parts play together, so only muted
  parts go, where unmuted ones on other lanes cover them. Locked events and parts stay. Then the lanes with something on
  them close up, in their order; locked events move up with their lane. Locked tracks stay as they are, and the command
  is refused when all of `tracks` are locked ([track-lock.md](track-lock.md)).
- **Tracks from lanes** (p. 227, #2894). `track.fromLanes` makes a track of each lane with something on it: a copy of
  the track (`track.duplicate`: channel, inserts, settings, automation and versions) right below it, in the lanes'
  order, named "Bass Lane 1" for the track Bass. The lane's events and parts move onto it with their ids, pattern
  events onto the copy's patterns. The track itself stays, empty. Crossfades between events on two lanes end. Tracks
  with one lane or none stay as they are.
- **Reordering lanes** (p. 227, #3371). `track.moveLanes` puts `lanes` of a track before another of its lanes, one undo
  step "Move Lanes". All that lies on a lane goes with it, locked takes too, and so do its solo and its height; the
  order of the lanes changes nothing that plays. Locked tracks refuse it.
- **Lane heights** (p. 227, #3371) are the track layout's ([track-list.md](track-list.md)): `trackLayout.set`
  `laneHeights`, by track and lane, settings saved with the project and no undo steps; a lane without one is as high as
  its track. As a move of lanes is an undo step but a height isn't, the project keeps the heights by a number of each
  lane's own, and the track keeps the order of those numbers (`Track::laneOrder`, `laneKey` in `document.h`). So a
  height stays with its lane through `track.moveLanes`, Clean Up Lanes, undo and redo. The project file has them by the
  lanes' places.
- **Delete Overlaps on lanes** (p. 227, #3371). `event.deleteOverlaps` ([hitpoints.md](hitpoints.md)) takes selected
  audio events of a track, or of an audio part, that lie on more than one lane as takes (`mergeLanes` in `lanes.cpp`):
  it cuts out what the others of them in front hide, as Clean Up Lanes finds it, and puts the rest onto the first of
  their lanes. Crossfades between them stay. It also cuts where Clean Up Lanes wouldn't, as the command is there to
  remove the takes in the background: into a fade, and in events that play through the time stretcher, which starts anew
  at a cut. Events that aren't selected count for nothing.
- **Set to Region** (p. 226, #3371). `event.setToRegion` makes an audio event play a region of its clip: it keeps its
  position, lane and place in the stack and gets the region's start and length. A cycle recording's clip has a region
  per take ([cycle-recording.md](cycle-recording.md)). What quantizing or slicing remembered of the event's audio goes.
- **Lanes and track versions** (p. 237, #3371) are made of each other by `trackVersion.toLanes` and
  `trackVersion.fromLanes` ([track-versions.md](track-versions.md)).
- **Muted takes.** Whether a muted audio event hides what lies behind it is the user setting
  `editing.treatMutedAudioLikeDeleted` (reference manual p. 1597; p. 228 advises turning it off when assembling
  stacked takes). On, the default, a muted event is treated as deleted: it plays nothing and covers nothing, so the
  event behind it plays (`makePlaylist` leaves it out). Off, it keeps its place in the stack: it plays nothing but
  silences what lies behind it, so a muted take in front keeps covering the takes behind it. A muted event never
  crossfades, whatever the setting (`crossfadeApplies`): with the setting off, the take behind a muted one crossfaded
  from it stops where the muted one starts. The setting covers audio events only, as p. 1597 names them: a muted
  audio part plays nothing and covers nothing either way, so the events behind it play (`inPart` in
  `rendersnapshot.cpp`). Snap to Zero Crossing follows the setting as playback does (`snap.zeroCrossings`,
  [snap.md](snap.md)).

The acceptance test records nothing: it puts two takes of a ramp file on lanes 0 and 1, comps lane 0 from 300 to
600 samples, renders through the dummy device and finds every sample of the first take in the range and of the
second around it; undo brings back the second take everywhere, redo the comp (`tests/comping_tests.cpp`, which also
checks `event.toFront` and `event.toBack` on audio and MIDI takes, splits, the project file and undo, the stack order of
takes copied,
pasted or brought to the front together, `lane` on the commands that add events and parts, and that a muted take in
front silences the take behind it only with `editing.treatMutedAudioLikeDeleted` off, also where the take behind
crossfades into it). It also renders the overlap of a split's pieces before and after a second split, after undo, redo
and loading; names overlapping pieces of a split in both orders to copy them and bring them to the front; checks that a
split at several positions and a second split change no event in front of the split one; and loads a file whose
GNUbase entry gives two overlapping events one place without ranks, as files from before #1189 can, and renders the
overlap, snaps in it, copies the events and brings them to the front named in both orders: the one with the higher id
stays in front. Where the ranks of a split's pieces disagree with their ids (the first piece split again: its newest
piece is behind the piece after it, which is moved to overlap it), the piece in front by its rank plays in the
overlap, its zero crossings are the ones snapped to, and it stays in front in copies and when the pieces come to the
front, named in both orders; each order undoes its bringing to the front, so that both meet the pieces at one place.

`tests/comping_tests.cpp` also cleans up lanes: comped takes, a take that shows on both sides of a shorter one, a locked
one, audio parts, also with events past their edges, and muted MIDI takes, with undo; and random takes with fades, auto
fades and crossfades, muted ones and a clip at another sample rate, whose render before and after must be the same bits.
It makes tracks of lanes with audio parts, crossfades and pattern events, and refuses a frozen track.
`tests/tracklist_tests.cpp` runs both from the track list's context menu. `tests/comping_tests.cpp` also comps inside an
audio part, splitting only its takes and leaving the part and other events alone; `tests/audioparteditor_ui_tests.cpp`
covers the editor's comp tool. It also merges takes in comps, sizes takes and moves splits, up to other takes and
locked ones, and solos lanes, with undo, the project file and Clean Up Lanes (#3371). It reorders lanes with their solo
and heights, through undo, the file and Clean Up Lanes, deletes the overlaps of comped takes on a track and in an audio
part, which play the same then, and sets an event to another region.

## Event display and track list

- **Show Lanes.** `EventDisplay::showLanes` (the track control `showLanes`, Show Lanes, on by default on these tracks;
  the track list's context menu: Show Lanes, the UI command `track.toggleLanesSelected`) shows an audio, instrument or
  MIDI track's lanes: a display lane per lane from 0 to the highest one its events and parts are on, below the track's
  own lane and above its automation tracks, as high as the track unless it has a height of its own. The audio events in
  an audio part don't count: their lanes are the part's, which the audio part editor shows
  ([audio-part-editor.md](audio-part-editor.md)); cycle recordings don't count them either. Each shows the events and
  parts on that lane; `laneTakes()` names the lane each display lane shows (-1 for a track's own and automation lanes),
  and the lanes have the track's id in `laneTracks()`. A part drawn with the draw tool or a file dropped on a lane goes
  on that lane (`lane` of `midiPart.add`, `audioPart.add`, `audioEvent.add` and `audioFile.import`). Which tracks show
  their lanes is view state, like folding. The track list's row reaches over its lanes, with its automation rows below
  them.
- **The lanes' headers** (p. 227, #3371): a `.lane-row[take]` per lane in the track's row, beside the lane, with its name,
  Lane 1 from the top, and Solo (`.lane-solo`, `.checked` while on), which sends `track.set` `soloLanes`. The track's own
  lane shows the takes on the lanes that a solo silences as muted, and they cover none that play. Hiding the lanes leaves
  their solo on.
- **Selecting, reordering and sizing lanes** (pp. 227, 237, #3371) in the headers, as tracks: a press selects a lane
  (`.selected`) and its track, with Ctrl (Cmd) or Shift beside the lanes selected already. A drag moves the selected
  lanes of its track, or the one dragged if it isn't selected, to where the line shows, within the track
  (`track.moveLanes`). A drag of a header's lower edge sizes its lane, with Ctrl (Cmd) all the track's lanes, and the
  release sends the heights it changed (`trackLayout.set`). Vertical zoom scales lanes as it does tracks. Create
  Versions from Lanes takes the selected lanes.
- **Clean Up Lanes and Create Tracks from Lanes**, below Show Lanes in the track list's context menu
  (`track.cleanUpLanesSelected`, `track.createFromLanesSelected`), run the engine's commands for the selected tracks;
  what the engine refuses shows in the notification of refused edits.
- **The comp result.** A track's own lane shows its audio events where none in front of them covers them, with
  their waveforms there, so it shows what plays; clicks there find the event in front. A muted event plays nothing
  and, with `editing.treatMutedAudioLikeDeleted` on (the default), covers no event that plays, as in `makePlaylist`:
  it shows, muted, where no other covers it. With it off, a muted take in front covers what lies behind it and shows
  muted there. `EventWaveforms` keeps an event's waves apart by their order, as an event can show on its track's lane
  and on its own.
- **The comp tool** (`comp`, the toolbar's and the toolbox's Comp, `tool.comp` without a key, after the range
  selection tool, as in the reference's toolbar; `src/ui/comptool.cpp`): a click on a take brings it to the front
  (`event.toFront`), and on a lane a click on one in front already sends it back (`event.toBack`; a MIDI part is muted),
  so clicking twice toggles it. Shift and a click selects it, and a drag on a lane of a track whose lanes show comps the
  range dragged, its edges snapped (`event.comp`), showing it as `.tool-rectangle` while dragging. Alt and a click splits
  every take there (`range.split`), Alt, Shift and a drag, or the tool modifier Slip Event Content, slips the content of
  the take and of those that start and end with it (`event.slip`), and Ctrl/Cmd auditions from the click on while the
  button is held: on the track's own lane what the track plays, on a lane the take there. Auditioning MIDI waits, as with
  the play tool. Its pointer is the OS's arrow, or that of what a press does ([tools.md](tools.md)).
- **The comp tool on the track's own lane** (pp. 228-229, #3371), also while its lanes are hidden: a drag in a take moves
  it across with the unlocked takes that start and end with it, on all lanes. A drag at its start or end, within 6 dp,
  sizes them (`event.resize` with `takes`), and where another take is right beside it, moves the split between them. The
  takes dragged become the selection. Video events are moved, sized and split the same way, but don't stack: a click
  doesn't bring them to the front, and they have no handle.
- **Set to Region** in an audio event's context menu (`#to-region-submenu`, p. 226, #3371) lists the regions of its clip
  by name, the one it plays checked, and is hidden for clips without regions.
- **A take's handle** (pp. 226, 228, #3371), in the middle of a take's lower border with the object selection tool (16 by
  12 dp, on takes at least 48 dp wide), where the pointer is a hand and the take under the mouse shows the comp tool's
  symbol (`.take-handle`, a `.part-mark` as the other marks on events): on a lane a click there does what the comp tool's
  does, and on the track's own lane, where events are stacked, it opens the To Front list as a menu (`#to-front-menu`).
- **The audio part editor's comp tool** (audio-part-editor.md; the drag is Kuhbeat's own addition, as the reference's
  audio part editor tool only brings a take to the front, p. 228): a click brings the pressed take to the front and a
  drag on a lane comps the range in the pressed event's part, or the active part, showing `.ape-rectangle` while
  dragging; the part stays whole.
- **Bounce Selection** makes one continuous event of the comped takes ([bounce-selection.md](bounce-selection.md)).

Tests: `tests/eventediting_tests.cpp` shows a track's lanes, checks that the track's lane shows only the take in
front and that a muted take covers nothing, and covers what lies behind it with `editing.treatMutedAudioLikeDeleted`
off, brings a take to the front with a click, comps a range with a drag and draws parts on lanes. It also checks that
the track's lane shows the pieces of a split whose ranks disagree with their ids by their ranks, and that of two
events at one place without ranks, loaded from a file, it shows the one with the higher id in front; a click in the
overlap finds the one in front in both. It sizes, moves, splits, slips and auditions takes with the comp tool on the
track's own lane, and toggles takes with it and with their handles. `tests/fileimport_tests.cpp` drops a file on a lane,
`tests/tracklist_tests.cpp` shows, solos, selects, reorders and sizes lanes in the track's row, and
`tests/uiapp_tests.cpp` opens the handle's menu, sees the handle on the take under the mouse and sets an event to a
region from the context menu.
