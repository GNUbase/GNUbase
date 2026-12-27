# Audio quantizing

Quantizing audio event starts, warp quantizing by time stretch and quantizing several audio tracks together
(#145, reference manual pp. 367-380). The grid, the groove and how far things move are the quantize settings of
[MIDI quantizing](quantize.md); the hitpoints are those of [hitpoints.md](hitpoints.md), the warp markers those of
[warp.md](warp.md).

## Audio event starts

`quantize.apply` and `quantize.reset` take audio events as well as MIDI notes: `events`, and with `audioParts` every
event of those audio parts (p. 369). An event moves so that its snap point, or without one its start, moves toward the
grid as a note's start does: strength, catch range, safe range, randomizing and grooves alike. The randomizing is
seeded by the position, not the event, so events at the same place move alike. Locked events stay, also when
resetting.

As with notes, an event keeps where it was before it was first quantized and where quantizing and the quantize panel's
length changes left it (`AudioEvent::quantizeOrigin`, saved in `gnubase.json`): a position, an offset, a length and a
crossfade for each of the two states, as a note's origin keeps its timing. Quantizing again starts from the original
unless it is soft, and `quantize.reset` puts back all four, so it also undoes what the panel's Crossfade step cut and
stretched (pp. 367, 379). An event moved by other means since is where it is, and its origin no longer counts (p. 375);
an offset, a length or a crossfade changed by other means since stays, and counts as the original from then on, as a
note's length or velocity changed by other means does. Each of the four is judged by itself, so on a slice whose start
the Crossfade step stretched and whose end the user then trimmed by hand, resetting puts the stretched offset back but
keeps the hand-set length, and the slice's end moves in the clip by the stretch: {5960, 160, 16896} resets to {5960,
5960, 16896} (#1333).

Resetting puts back the crossfade the event had before quantizing, so the ones `quantize.crossfade` made go and one
made by hand stays: resetting returns to the original, unquantized state (p. 367), and a crossfade from before
quantizing is part of it. Which crossfade that was is our reading of the state, not something the reference manual
spells out.

Copies of an audio part (`event.copy`, `event.duplicate`, `event.fillLoop`) keep their events' origins, with the
crossfades in them from the copies of the events, or from none where that event isn't in the part (#2166); so do the
events a shared copy gets when its group syncs. As for a moved part, an origin counts only on a copy in the place where
quantizing left the source, such as a part copied straight down onto another track: resetting it puts back its own
hand-made crossfade and removes the Crossfade step's.

Conforming or relinking media moves both saved timings and slice origins into the new file frames, in every track
version ([pool.md](pool.md)). Reset Quantize and the Slice Rules' Reset therefore restore the same source section after
a sample-rate conversion, bounded by the new end after a shorter relink. Saved crossfades scale each side with its own
source file; saved snap points and fade outs stay within the new file and the restored event's fade room.

A new sample rate of the project (`project.set`) moves both saved timings and slice origins on linear tracks with their
events (#2957).

Splitting a quantized event (`event.split`) gives each piece an origin of its own, so that resetting puts both back
where they were and they tile again: the piece after the split was as far from its original, in samples, as the split
is from where quantizing put the event, and its original offset and length are the recorded original's, cut where the
piece before it ends, not its current ones: with a start the Crossfade step stretched, those would reset it to the
wrong section of the clip and leave a gap before the next slice (#1333). The distance goes through samples because a
musical event's position is in ticks while its audio keeps its length in samples, so the tempo between the two counts.
A piece keeps no origin when its event was moved by other means since the panel left it.

The panel can also have made the event longer than its original: every slice the Crossfade step crossfades into the
next one is longer by the crossfade, and a slice whose start it stretched by the stretch, so a split can fall further
from the event's start than the original's length. The piece before it then keeps at most the whole original, and the
piece after it gets none of the original's length, even where it plays frames of the original, since the piece before
it takes all of them back: resetting removes it, in the same undo step, and lists it in `removed` (#1435). Reset
Quantize returns to the original, unquantized state and resets the panel's length changes (p. 367), and that state has
nothing where the piece is. Splitting such a piece again gives two pieces that resetting removes. A piece whose end was
trimmed by hand since has a length set by other means, which counts as its original as any such length does: resetting
keeps it, moves it back by the distance its event moved and leaves it that length, past the end of the original.

An event that crossfaded from the split event now crossfades from the piece after the split, and its origin's crossfades
follow, so that resetting still takes out one the panel made and keeps one made by hand, from the piece that is then the
neighbour before it. When the piece after the split has nothing of the original, the crossfade from before quantizing
stays with the piece before it, the whole original, and resetting removes the piece after the others are back, so that
crossfade comes back. Removing the piece moves every crossfade still from it to the piece before it, the whole original
again, as gluing moves crossfades to the event it keeps (#1566): that of a neighbour left out of the reset or locked,
and one changed by hand since quantizing, which counts as the neighbour's original. It plays where the two overlap. The
piece before is the event of the piece's track and clip that the piece crossfaded from, which grew into the piece by the
Crossfade step (#1723), as long as it still plays into the piece's start, also when another event ends exactly there,
such as an overlapping copy (#1805), or else the one that ended where the piece starts, within the rounding of a musical
position (#1642); without one, such as after the event the piece was split from was removed, trimmed or moved away by
hand, the crossfade ends, rather than coming from another copy of the clip on the track. The neighbour's origin follows,
so resetting it later still brings back the crossfade from before quantizing, or keeps the one changed by hand. An
original crossfade from an event that is gone, such as one removed by hand since, doesn't come back: resetting leaves
the event without one.

Locked events stay as they are when resetting, a piece with nothing of the original too, and so do the warp markers
that resetting would put back for them: a locked event is protected from being moved and edited (p. 276), and
quantizing leaves it alone as well; a crossfade from a piece that resetting removes goes to the piece before it.
Whether a part's lock protects its events is #1076's question. `src/engine/document/audioquantize.cpp` has the
functions; the commands stay in `midi/quantizecommands.cpp`.

## Warp quantizing

With `warpQuantize` in the quantize settings (the Warp Quantize On/Off switch, p. 370), `quantize.apply` quantizes
the audio inside each event by time stretch instead of moving the event: the warp markers of its clip inside the event
move so that they play on the grid. A clip without markers there gets one at each of its hitpoints that count, where
it plays now. For each grid position the marker nearest to it goes toward it; the others keep their places relative to
the markers around them that move and the event's start (p. 370's 1/4 grid on sixteenths). An event that starts
inside its clip gets a marker at its start, so that it keeps playing the same audio there. Each marker's target is
found by bisection through `warpedOffset`, so musical mode and the definition grid are taken into account, between
targets that keep the sections around the marker within the real-time stretcher's range (4 times as long to a
quarter, or 100 times to a tenth with the spectral presets, [warp.md](warp.md)): a marker the grid would take further goes as near as it can.

The clip keeps its markers from before (`ClipWarp::quantizeOrigin`, saved with the warp): quantizing several events
of a clip starts from them once, and `quantize.reset` puts them back while the markers are still what quantizing made
of them; markers made from hitpoints then go again.

### A selection range

`quantize.apply` with `start` and `end` (project samples, both or neither) warp quantizes only the selection range of
the events between them (p. 370): the markers inside it move, and those made of hitpoints come only from inside it. A
marker at the range's start and one at its end, where those frames play now, keep the audio outside the range where it
plays, and the markers inside take their places relative to those two instead of the event's start and end. Quantizing
a range starts from the markers as they are, not from the originals, so that a range quantized before keeps what it
got; `quantize.reset` still puts back the markers from before the first quantizing, the range markers going with the
rest. An event the range doesn't reach changes nothing. Without `warpQuantize` a range is refused: the reference
manual only quantizes a range by time stretch.

## Several audio tracks

The quantize panel's Slice Rules, Warp Marker Creation Rules and Crossfades sections (pp. 370-372, 378-380) are engine
commands on the events of several tracks. Each is one undo step.

| Command | What it does | Reference |
|---|---|---|
| `quantize.slice` | Cuts every event `offset` ms before each position, gives each slice that starts there its snap point at the position and clears the snap point of every other slice | pp. 370, 378-379 |
| `quantize.createWarpMarkers` | Adds a warp marker at each position to every event's clip, changing nothing until it is quantized | pp. 371-372, 379-380 |
| `quantize.crossfade` | On each track: an event overlapping the next ends where it starts, an event after a gap starts where the one before ends, then each goes `length` ms into the next with a crossfade. `quantize.reset` undoes all of it | pp. 367, 379 |
| `quantize.nudgeCrossfade` | Moves each crossfade into one of the events by `amount` ms (default 1, negative earlier): the end of the event before and the start of the event alike, so the crossfade keeps its length. `quantize.reset` undoes it too | p. 379 |
| `quantize.slicePositions` | Where `quantize.slice` would cut with the same parameters, changing nothing: the cutting positions. None, rather than an error, without hitpoints | p. 378 |
| `quantize.resetSlices` | The Slice Rules' Reset: puts the slices back together into the events they were cut from, as those were before slicing | p. 378 |
| `quantize.resetWarpMarkers` | The Warp Marker Creation Rules' Reset: removes the warp markers `quantize.createWarpMarkers` made | p. 380 |

The positions are the hitpoints that count of the events' clips: those of the tracks with the highest priority
(`priorities`, 0 to 5 per track, default 1; 0 leaves a track out), then those of the others with none of a higher
priority, or of the same priority earlier, within `range` ms. `range` says when hitpoints on *different* tracks mark the
same beat (pp. 378, 380): two of one track, such as a flam, stay two positions, while two events of one track whose
hitpoints coincide give one position between them. Slicing all tracks at the same places with the slices snapping there
is what keeps them phase coherent: `quantize.apply` then moves the slices of every track at a position by the same
amount. A slice that starts at no position gets no snap point at all, so it snaps at its start like the same slice on
every other track, instead of keeping the one `event.split` copied from its event. Warp quantizing several tracks
stretches each clip by itself, so it doesn't keep them phase coherent (p. 371).

`quantize.crossfade` records what it changed in each event's origin, so that a later `quantize.reset` puts every slice
back to its position, offset, length and crossfade, and the slices tile again with no overlaps and no gaps left: Reset
Quantize resets the length changes made in the quantize panel too (p. 367), and crossfades are such changes (p. 379).
What the user changed by hand since is not: resetting only puts back a part of the event that still is where the panel
left it.

`quantize.nudgeCrossfade` moves the audio a crossfade plays, for example off an attack that the slices' Offset didn't
keep clear (p. 379): the event the crossfade comes from ends that much earlier or later, and the event it goes into
starts there, playing its clip from that much earlier or later. A crossfade moves only as far as both clips have audio
and it still plays, so a step that would take it past either clip's start or end leaves it where it is; locked events
stay. It records what it changed in the events' origins as `quantize.crossfade` does, so resetting still puts every
slice back. Quantizing again measures the snap point from the offset the event had before quantizing and then moves
the event by how far its offset changed since, so a nudge that took a slice's start past its snap point leaves the
slice where it is rather than sending it back to the grid with the nudged offset, which would play its audio that much
earlier (#1581).

### The Reset buttons

The Slice Rules' Reset takes the slicing back and returns the events to their original state (p. 378), and the Warp
Marker Creation Rules' Reset takes back the markers Create made (p. 380), so each needs to know what the panel made,
also after other steps such as quantizing and crossfading have changed it.

`quantize.slice` keeps in each event it cuts what the event was before (`AudioEvent::sliceOrigin`: its unquantized
position, offset, length and crossfade, its snap point and its fade out, which `event.split` gives to the last slice),
and each slice keeps the event's id (`slicedFrom`), both saved in `gnubase.json`. `event.split` makes a piece of a slice
a slice of the same event, so a slice split by hand since goes too, and slicing the slices again keeps the first event's
origin. `quantize.resetSlices` takes any of the event or its slices: it removes the slices on the event's track, in one
undo step, and gives the event back what it was, whole and unquantized, so `quantize.reset` has nothing left to do for
it. Crossfades from the slices go to the event, as removing a piece moves them for Reset Quantize. An event that is
locked or has a locked slice stays as it is, slices and all. A slice moved to another track since is left alone; a copy
of a slice or of the event, made with the clipboard or by duplicating, is the user's own, with neither (#1668), so that
resetting neither puts a copy of the event on top of the event nor removes copies of its slices. The slices of a
duplicated or imported track, also those of its other versions, and of a duplicated version are slices of the copy of
their event, which resets them. Their origins' crossfades, like those of the copies' quantize origins, come from the
copies of their events, or from none where that event isn't copied (#2136), so that resetting a copy puts back its own
crossfade. The origin changes its time base with the track's (`rebaseTrack`) and with the event's when the event moves
onto a track of the other time base, alone or in an audio part, so the file keeps it and the event gets its start back
in that one. It also moves with the event's audio part, also when sizing the part moves its contents, so resetting puts
the event back where the part has it now, still in the part (#1728); slices moved without a part go back into the event
where it was sliced.

`quantize.createWarpMarkers` keeps the clip frames of the markers it adds in the clip's warp (`ClipWarp::created`,
saved with the warp), and `quantize.resetWarpMarkers` removes the markers at those frames from the clip, also once
warp quantizing moved them, and from the markers warp quantizing keeps for `quantize.reset`: the clip's own markers
stay, and resetting the quantizing still puts those back. Locked events' clips keep them. Removing markers
(`clip.removeWarpMarkers`, `event.unstretch`) takes their frames out of `created` too, so a marker the user adds at
such a frame later is the user's own.

## Groove quantize presets from hitpoints

`quantize.extractGroove` makes a groove preset of an audio event's hitpoints that count with `event` instead of a MIDI
part (Create Groove Quantize Preset, pp. 367, 373): a groove position at each, the groove as long as the event and
repeating from its start, named by default after its clip; `length` goes with `part` only and is refused with `event`.
It is the groove `event.fromHitpoints` with `groove` makes the project's settings ([hitpoints.md](hitpoints.md)), kept
as a preset, so it is on every Quantize Presets menu.

## In the UI

`src/app/appquantize.cpp` and `ui::QuantizePanel` (`src/ui/quantizepanel.h`), as for MIDI ([quantize.md](quantize.md)):

- **Edit > Quantize and Reset Quantize** (and the panel's Apply and Reset) take the project window's selected audio
  events and audio parts too, with its MIDI parts in one `quantize.apply` or `quantize.reset`. With a selection range
  (the range selection tool), they take the audio events on its tracks that it reaches instead, so that Reset Quantize
  and Create Groove Quantize Preset leave the others alone, and Quantize sends the range as `start` and `end`, which
  warp quantizes the range (p. 370); with Warp Quantize off the engine refuses it, and the refusal is logged, as a
  refused Slice is (#1668). Which events the range reaches is where the project window shows them
  (`ui::EventDisplay::audioEventSpans`, worked out once per project update): an event in an audio part by its own
  span. Quantize MIDI Event Ends and Lengths and Freeze MIDI Quantize stay MIDI only.
- **Warp Quantize On/Off**: `#quantize-warp` in the panel, next to the strength, and `#toolbar-quantize-warp` in the
  toolbar's quantize section, where it is the first thing to go when the toolbar has no room for all its sections
  (`fit="spare"`, [docking.md](docking.md)).
  Both are `.checked` while `warpQuantize` is on and switch it with `quantize.set`.
- **Several audio tracks** (`#quantize-tracks`, below Apply): the Hitpoint Tracks (`#quantize-hitpoint-tracks`, pp. 378,
  380), Range (`#quantize-range`) and Offset (`#quantize-offset`) in ms, Slice (`#quantize-slice`), or with warp
  quantizing on Create (`#quantize-create-markers`; the other one is `.hidden`), and Crossfade Length
  (`#quantize-crossfade-length`) with Crossfade (`#quantize-crossfade`). Reset (`#quantize-slice-reset`) is next to
  Slice and sends `quantize.resetSlices`; with warp quantizing on, Reset (`#quantize-markers-reset`) is next to Create
  and sends `quantize.resetWarpMarkers`. Each sends its engine command with the open audio part editor's selected events
  when it has any (the lower zone's only while its tab shows), or else the project window's selected audio events and
  those of its selected audio parts; Slice selects every slice in the editor when the events came from there, or else in
  the project window.
- **Cutting positions** (p. 378): while the panel is open with Slice Rules (warp quantizing off), the project window
  marks where Slice would cut the selected audio events (the audio part editor's selection when it has any, the lower
  zone's only while its tab shows, or else the project window's) with a vertical `.cutting-position` line over the event
  lanes. The panel asks `quantize.slicePositions` with its Range, Offset and priorities after every selection change and
  project update and when one of those changes, and `ui::EventDisplay::setCuttingPositions` shows them. Each line shows
  that is at least 4 dp after the one shown before it, so zoomed out two hitpoints close together, such as a flam, leave
  one line and the others stay (#1668): the reference manual shows them once the zoom is high enough without saying how
  high. Closing the panel takes them away.
- **Hitpoint Tracks** lists the tracks of those events whose clips have hitpoints, in the project's track order, each
  with its priority in a value field (`.quantize-priority`, its `track` attribute the track's id): 0 to 5, dragged up or
  down or typed, 1 until it is changed. Slice and Create send them as `priorities`, so 0 leaves a track's hitpoints out.
  The list follows the open audio part editor's selection (checked every step, so that a change of the lower zone's tab
  counts too, and refreshed only when its audio selection changed), the project window's selection
  (`ui::EventDisplay::onSelectionShown`) and every project update; a track keeps its priority while the panel is open,
  also when it leaves the list and comes back, until another project is new or opened (`project.reset`): track ids start
  at 1 again in every project. The reference manual shows the priority as up to five stars, dragged left or right (p.
  378); a value field is the panel's own widget for a number, and it drags vertically as every value field does. Nudge
  Crossfade Left and Right (`#quantize-nudge-left`, `#quantize-nudge-right`, next to Crossfade) send
  `quantize.nudgeCrossfade` with -1 and 1 ms. Open Crossfade Editor (`#quantize-crossfade-editor`) runs the UI command
  `audio.crossfadeEditor`, which opens the crossfade editor ([fades.md](fades.md)) of the first crossfade into or out of
  a selected audio event, as Crossfade (`audio.crossfade`) does when there is one, but never crossfades events itself.
- **The sample editor's toolbar** has the quantize functions of the project window's toolbar (p. 367): Apply
  Quantize, Quantize Presets, Soft Quantize, Warp Quantize On/Off and Open Quantize Panel (`#toolbar-quantize` in its
  window, a `ui::QuantizePanel` toolbar section). Run there, Quantize and Reset Quantize, from the toolbar, the Edit
  menu or a key, take the event the sample editor edits, not the project window's selection.
- **The audio part editor's toolbar** has the same section (`#ape-quantize-*`, [audio-part-editor.md](audio-part-editor.md)):
  Apply Quantize from the editor's zone quantizes its selected events.
- **Edit > Advanced Quantize > Create Groove Quantize Preset** (`edit.createGrooveQuantize`) takes the first selected
  audio event when no MIDI part is selected, and makes its groove the project's settings, as for a MIDI part. A
  refusal, as for an event without hitpoints, is logged, as a refused Slice is.

Group editing (p. 274, [folder-tracks.md](folder-tracks.md)) selects the events of a folder's tracks at the same
place together, so the commands for several tracks take the edit group as the reference manual's procedures do; they
still take whatever events are selected, of any tracks. Ctrl and a click on a selected event of an edit group takes
the whole group out of the selection (#1668).

## Checks

`tests/pool_tests.cpp` checks both resets after conforming and shorter relinking, including inactive track versions,
crossfades between files at different rates, saved snap points, stretched fade outs and empty quantize originals.

`tests/audioquantize_tests.cpp`: event starts and snap points to the grid, strength, soft quantizing, reset, events
moved since, audio parts, locked events, the catch range, errors and the origin saved with the project; splitting a
quantized event and resetting both pieces, on a linear and on a musical track whose tempo changes under it; warp
quantizing a loop played on eighths with a quarter grid, rendered, with reset and existing markers, and a musical clip
whose project runs at half its own tempo, and a locked event's markers staying; several tracks sliced by priority and
range, quantized and crossfaded, then rendered with the second track's audio inverted: the sum is silence, so they
stayed phase coherent; the range leaving a flam on one track two positions, and hitpoints of one track at the same place
giving one position; slicing clearing the snap points it doesn't set; soft and rough quantizing moving the slices of two
tracks alike; resetting after a crossfade that cut an overlap and one that closed a gap, putting every slice back to its
position, offset and length and removing the crossfades, also across a save and a load; splitting a slice whose start
the Crossfade step stretched and resetting both pieces, so that they tile the original slice again, splitting one inside
the stretch at its start and inside the part the step added to it, where resetting removes the piece after the split in
one undo step unless it is locked, the tail of a slice the step stretched at its start and made longer than its
original, and a crossfade into the next slice following such a split; a crossfade made by hand before quantizing coming
back from the piece before a split at the original's end, whose piece after it resetting removes: all at once, with undo
and redo, the neighbour after the others, across a save and a load, through an audio part, with the piece split again,
and with the piece's end trimmed by hand, which keeps it; resetting keeping a crossfade the event had before quantizing
while the one the Crossfade step made goes, also across a save and a load and from the piece after a split of the event
it comes from; resetting keeping an end trimmed and a crossfade made by hand after quantizing, and an end trimmed by
hand on a slice the step stretched; resetting leaving a locked event where quantizing left it; a project file whose
origins keep no offset or length yet; warp markers for several tracks of the same priority; Nudge Crossfade right, left
and back, with reset after it, not past a clip's start and not with a locked event, and quantizing again after it, also
on a musical track at 97 BPM; a crossfade from a piece that resetting removes going to the piece before it, of a locked
neighbour, changed by hand and from a piece the event before grew into by the Crossfade step, also over an overlapping
copy that ends at the piece but not once that event was moved away by hand, ending without the event the piece was split
from, and an original crossfade from an event removed by hand not coming back; a groove preset from an audio event's
hitpoints that then quantizes another event, its name and its errors; the Slice Rules' Reset after slicing, quantizing
and crossfading two tracks, with undo, from any slice, with a slice split by hand, across a save and a load, after
slicing the slices again, with a locked slice, with the event's fade out and on a track whose time base changed since
slicing, also across a save and a load, and after the event's audio part moved or its start was sized with the contents,
also onto a musical track across a save and a load; copies of slices with no origin, and a duplicated or imported track
resetting its own; a duplicated track, a duplicated version and an imported track resetting quantized and crossfaded
events and slices of a crossfaded event to the crossfades from the copies of their events, as a plain or shared copy of
an audio part does for quantized events; the Warp Marker Creation Rules' Reset keeping the user's own marker, after warp
quantizing and across a save and a load, with a locked event, and leaving a marker added where a removed one was; warp
quantizing a selection range, rendered, with a range the event doesn't reach, a second range and its errors; the cutting
positions where Slice then cuts, none without hitpoints, and no undo step. `tests/audioquantize_ui_tests.cpp` drives the
app with `ui::Automation`: Edit > Quantize and Reset Quantize on a selected audio event, the sample editor toolbar's
Apply Quantize on the event it edits, Warp Quantize On/Off, the panel's Slice, Apply, Crossfade, Nudge Crossfade, Open
Crossfade Editor and Create on two tracks, the Hitpoint Tracks following the selection and a track at priority 0 leaving
its hitpoints out of Slice and of Create, the priorities forgotten in a new project, and Create Groove Quantize Preset
from a selected audio event, logged when it is refused, and from the event a selection range reaches; the panel's two
Reset buttons after Slice and Apply and after Create, Edit > Quantize on a selection range with Warp Quantize on, and
with it off logging the refusal, Reset Quantize on a selection range leaving an event outside it as it is, and with
Group Editing on every track of the folder, and the cutting positions following the selection, the zoom and Warp
Quantize On/Off, and going with the panel; the panel's audio sections (Hitpoint Tracks, cutting positions, Slice, Apply,
Crossfade, Nudge Crossfade, Slice Reset, Create and markers Reset) following the open audio part editor's selection and
falling back to the project window's when it has none, with every slice selected in the editor after Slice, Slice again
after Slice Reset and after its undo, the cutting positions asked again only when the editor's audio selection changed,
the lower zone's editor ignored while another tab hides it, with the panel and cutting positions following the tab to
the Mixer and back to the editor. `tests/eventediting_tests.cpp` selects MIDI and audio parts with Group Editing, not
one on another lane, by the outermost folder with Group Editing, and takes a group out with Ctrl and a click.