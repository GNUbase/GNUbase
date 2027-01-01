# Fades and crossfades

Fades, crossfades and auto fades of audio events and clips (#138). How they play is in [playback.md](playback.md).

- **Fades** (#138): audio events and clips have a fade in and a fade out, each a length in samples and a shape
  (`linear`, `exponential`, `logarithmic`, `sCurve`, `equalPower`; `audioEvent.setFades`, `clip.setFades`), or a curve
  drawn with points (see below). An event's fades are part of the event and move with it; a clip's fades apply wherever
  the clip's start or end is played. A **crossfade** belongs to the later of two overlapping events on a track and names
  the earlier one (`crossfade.set`, `crossfade.remove`): its mode is `equalGain` (the two curves add up to 1),
  `equalPower` (their squares add up to 1) or `custom` (two shapes of their own), the fade in and the fade out each have
  their own length, so crossfades can be asymmetric, and each curve has a splice point (see below). A crossfade plays
  only while the later event starts inside the earlier one and ends after it, both on the same track and neither muted
  (`crossfadeApplies`); after an edit that ends this it rests, and both events play their own fades at those ends.
  **Auto fades** are project settings that a track can override (`autoFades.set`): short fades in and out, and
  crossfades wherever an event starts or ends on top of another one, 1 to 500 ms long. They don't stack with an event's
  own fades: an auto fade goes only where an event has no fade of its own at that end (nor its clip's file one there, as
  a bounced one's has: the clip's `fadedIn` and `fadedOut`, [bounce-selection.md](bounce-selection.md)), and where an event with a fade of
  its own starts or ends on top of another one, its fade is the auto crossfade's and the event behind fades with the
  mirror image over the same stretch.

## Curves drawn with points

Reference manual pp. 386, 390. Instead of a shape, a fade's curve can go through points of its own: `points`, each a `position` through the fade from above 0 to below 1, rising, and a `gain` from 0 to 1 as for a fade in, at most 64 (`engine::Fade`, `validFadePoints`). The curve goes from silence at 0 through the points to full volume at 1, and a fade out plays it backwards, as it plays a shape. `interpolation` is what the Curve Type buttons choose: `spline` (the default), a cubic through the points whose slope at each is that from the point before to the one after, kept from 0 to 1; `dampedSpline`, the same with the slopes limited as a monotone cubic needs them (0 at a point higher or lower than both its neighbours), so it never goes beyond the points on either side; `linear`, straight lines (`engine::fadeGain`, `src/engine/audio/fades.h`).

`audioEvent.setFades` and `clip.setFades` take `points` and `interpolation` with a fade, and `project.get` and `gnubase.json` have them, only for a fade with points. A length alone keeps the points; a shape without points drops them, and `points` `[]` go back to the shape. Playback, the event display's fade lines, auto crossfades (where an event with a fade of its own drawn with points starts or ends on top of another, the one behind fades with the mirror image: the points mirrored, `mirroredPoints`), offline processing of warped clips and hitpoint slices all play the curve. The fade dialog draws them: each fade has a fade display (`<fadedisplay>`, [widgets.md](widgets.md)) where a click adds a point, a drag moves it and a drag out of the display removes it, and a Curve Type field (Spline, Damped Spline, Linear) for the Curve Type buttons. It shows the first event's curves, and the events get the curves it shows; choosing another shape, or a preset, gives the shape without points.

Crossfades have them too (p. 390): `crossfade.set` takes `points` and `interpolation` for the fade in, `outPoints` and `outInterpolation` for the fade out, as `audioEvent.setFades` takes a fade's, and `project.get` and `gnubase.json` have them in the crossfade, only for a fade with points (`engine::Crossfade`, `crossfadeCurve`). A custom crossfade has both of its own; an equal gain crossfade's fade out mirrors the fade in's points (`mirroredPoints`), with its interpolation, so the two still add up to 1; an equal power crossfade has none, and becoming one drops them. Playback, audition and the fade lines play and draw them.

## Splice points

Reference manual pp. 390, 392. Each fade of a crossfade has a splice point: the point through its stretch where its
curve is halfway, the curve's middle handle, as a fraction from above 0 to below 1 (`Crossfade::splicePoint` for the
fade in, `outSplicePoint` for the fade out). Both are 0.5, the middle, at first. `crossfade.set` takes them like the
rest of the crossfade, keeps them when it isn't given them, and requires them between 0 and 1; `project.get` and
`gnubase.json` write them only where they aren't 0.5, and the default crossfade (`editing.defaultCrossfade`) and the
crossfade presets can keep them too. Equal gain and equal power give the fade out the fade in's splice point, as its
curve already follows the fade in's, so their gains (or squares) add up to 1 with it off the middle too; only a custom
crossfade has two, and `crossfade.set` refuses a differing `outSplicePoint` in the other modes. Playback stretches the
two halves of the curve from its splice point to the fade's ends (`GainRamp::splice`), so a fade with it at the middle
plays straight, and mirrored curves with the same splice point still add up to 1; different splice points make a custom
crossfade asymmetric. Auto crossfades have none: their curves are mirror images over the same stretch, halfway in the
middle. In the crossfade editor a dashed vertical line in each fade display marks its splice point, and the fade
display stretches the curve and the faded waveform around it as playback plays it (<fadedisplay>'s `splice`
attribute); the Overlap fields show and edit them as percentages of each fade's stretch, and the Splice Point Offset
field shows `outSplicePoint` minus `splicePoint` in percent. Symmetric Fades moves both together, and equal gain and
equal power always give the fade out the fade in's; OK sends them with `crossfade.set`, and As Default, Save Preset,
Recall Default and the presets keep them too. The advanced crossfade editor's single display of both events is below.

## The Fades menu's commands

Reference manual pp. 384-385, 388, 395. Each is one undo step in the engine, so MCP and Lua have them too.

- `range.fades` with `fade` `in` (Fade In to Range Start): the audio events on the range's tracks fade in from their start to the range's start, or to its end where the range covers their start. `out` (Fade Out from Range End): fade out from the range's end, or from its start where the range covers their end. `adjust` (Adjust Fades to Range): the fades at the event's edges that the range covers, both when the range is inside the event; a crossfade that plays where its events overlap within the range gets its fade in up to the range's end and its fade out from the range's start instead (p. 389), and its events' own fades stay. A fade that no longer fits next to the one set gets shorter. `crossfade` (Crossfade on a range, p. 388): the events on the range's tracks where the range touches their overlap, as `event.crossfade` does it with them, with the crossfades fitted to the range as `adjust` does it; a range that touches no overlap is refused. `remove` (Remove Fades on a range, p. 396): the crossfades that play within the range. Events on locked tracks stay as they are; a range with nothing else to change is refused ([track-lock.md](track-lock.md)).
- `event.crossfade` (Crossfade, key X): several events crossfade with each other wherever one starts inside the one before it on its track and ends after it; a single event with the events on either side of it. Crossfades there already stay. Two events next to each other that don't overlap but whose clips do (p. 388) are lengthened until they overlap by the default crossfade's length (`editing.defaultCrossfade`'s `length`, 10 ms at first), centred where they meet or in the middle of the gap between them, as far as their clips reach; on a range (`range.fades` `crossfade`) they overlap over the range instead. Only unlocked events in the same part and lane are lengthened, with `event.resize`, in the same undo step. Events that start together go by id, so that which of them crossfades doesn't depend on the standard library's sort.
- `event.removeFades` (Remove Fade In, Remove Fade Out, Remove Fades): the fades at those ends and the crossfades there.

## In the event display

`ui::EventDisplay` (`src/ui/eventfades.cpp`) shows and edits fades of audio events through the engine API.

- **Fade lines.** `<fade-lines>` (`ui::FadeLines`, [canvas.md](canvas.md)) over the waveforms draws each fade as its curve from the bottom of the inset lane to the top, with the shape the engine plays (`engine::fadeGain`); a crossfade that plays draws its fade in and fade out instead of the fades at the ends it joins, over the overlap unless it has lengths of its own. Auto fades have no lines, as in the reference (p. 396). The themes give the lines `stroke-color` and the handles `color` and `handle-size` (6 dp unless a theme says otherwise), and `event-inset` off the lanes' edges. While a drag moves events, their lines move with them.
- **Fade handles** (p. 383): squares at the top of a selected audio event where its fade in ends and its fade out
  starts. A press in the top 8 dp of a selected audio event, within 8 dp of a handle, drags it (an unselected event
  shows no handles, so none can be grabbed there), before resizing at the lower corners; the lines follow the drag. On
  release every selected audio event, and the others of their groups on hidden tracks
  ([parts-and-events.md](parts-and-events.md)), gets the length the pressed one got, in its own clip's frames and as far as it
  fits, in one `history.transaction` of `audioEvent.setFades`.
- **Mouse wheel** (p. 382): with `editing.wheelEventVolumeAndFades` on, Shift and the wheel over an audio event move the end of its fade in where the mouse is in the event's left half, the start of its fade out in its right half: up lengthens the fade by 10 dp of the display a line, down shortens it, from none to as far as the other fade leaves room. Each line is an `audioEvent.setFades` of the event under the mouse, an undo step of its own, with `wholeGroups`, so the other audio events of its group get the fade too; without Shift the wheel changes the event's volume ([volume-curves.md](volume-curves.md)).
- **The Audio menu's Fades submenu** (`resources/ui/project.rml`): the commands above on the selection range (`audio.fadeInToRange`, `audio.fadeOutFromRange`, `audio.adjustFadesToRange`) or the selected audio events (`audio.crossfade`, `audio.applyStandardFadeIn`, `audio.applyStandardFadeOut`, `audio.removeFadeIn`, `audio.removeFadeOut`, `audio.removeFades`), and Open Fade Editor(s) (`audio.fadeEditor`). With a selection range, Crossfade and Remove Fades act on the range (`range.fades` `crossfade` and `remove`). Crossfade opens the crossfade editor instead for a crossfade that plays between two of the selected events, or into or out of the one selected (p. 389), not for one with another neighbour of a selected event or one that rests, and so does a double click in a crossfade's zone, where its events overlap. A press in that zone and a drag out of the event's lane removes the crossfade (p. 396), as one `crossfade.remove`; a drag across the zone moves the event, as a press anywhere else in it does.
- **Fade dialog** (`resources/ui/fade-editor.rml`, pp. 385-387): the fade in's and fade out's curves and lengths in milliseconds, from the first selected event; OK gives them to every selected event, and the others of their groups on hidden tracks, as one undo step, the lengths only with Apply Length, which is off when the dialog opens (p. 386). Apply gives them as OK does and leaves the dialog open; Restore (p. 386) shows what the dialog showed when it opened again and, if Apply changed the events, gives them back the fades they had then, as one undo step (Restore fades). As Default (p. 387) makes the curves and lengths shown the default fades, the user settings `editing.defaultFadeIn` and `editing.defaultFadeOut` (a shape, the points and interpolation of a curve drawn with points, and a length in seconds; 10 ms linear fades at first), and leaves the dialog open. Its Presets menu (p. 386) shows a preset's curves, with their points, and lengths when one is chosen, a length standing for the preset's exact one while it shows it; Save Preset keeps what As Default would keep as a preset of the name typed, Remove Preset removes the one chosen.
- **Apply Standard Fade In and Out** (`audio.applyStandardFadeIn`, `audio.applyStandardFadeOut`, the Fades submenu, p. 385): the default fade in or out, its curve drawn with points too, on the selected audio events, in each one's clip frames and as far as the other fade leaves room, as one undo step.
- **Crossfade editor** (`resources/ui/crossfade.rml`, pp. 389-395), the simple one: the mode (equal gain, equal power,
  custom), the fade out's and fade in's curves, lengths in milliseconds up to the overlap and Overlap fields (their
  splice points, as percentages of each fade's stretch), the Splice Point Offset, and Remove. Equal gain takes the
  fade in's curve and mirrors it, equal power has none, custom both (`crossfade.set`). The editor follows its mode
  (p. 391): in Equal Gain the fade out's shape, Curve Type, points and display show the fade in's mirror image, an
  edit of either curve changes both, and a shape without a mirror (Equal Power's) leaves both linear; in Equal Power
  the displays show the quarter sines, without points, and the curve fields and displays are disabled; the curves
  Equal Power put aside come back with Custom, which gives each fade its own again, or Equal Gain. As Default (p. 391)
  makes the mode, curves, splice points and length shown (the longer of the two fades) the default crossfade, the user
  setting `editing.defaultCrossfade` (a 10 ms equal gain linear crossfade at first; curves drawn with points keep them
  as `crossfade.set` takes them, equal gain mirrors the fade in's and equal power has none, and the splice points are
  kept unless at the middle, 0.5), which new crossfades get: `event.crossfade` (Crossfade on events and on a range),
  and `crossfade.set` for a new crossfade without a mode, as the panel's Crossfade step of audio quantize and Close
  Gaps (Crossfade) of hitpoints make them; Recall Default shows it in the editor, its length up to the overlap. Both
  leave the dialog open. The default length is what events whose clips overlap are lengthened by; a crossfade between
  events that overlap already takes the whole overlap. The Play Fade Out, Play Crossfade and Play Fade In buttons
  (p. 392) audition the crossfade on its track with `audition.start`: the fade out's stretch up to the overlap's end,
  the whole overlap, or the fade in's stretch from its start, with the lengths the dialog shows, up to the overlap.
  Play Fade Out and Play Fade In give `events` with only the outgoing or the incoming event, so they play that event
  alone with its crossfade curve, and Play Crossfade both; closing the editor stops the audition (`audition.stop`).
  Its Presets menu (p. 391) shows a preset's settings as Recall Default shows the default's; Save Preset keeps what As
  Default would keep as a preset of the name typed, Remove Preset removes the one chosen. With Symmetric Fades on
  (p. 391), a change of the fade out's or the fade in's curve, length or Overlap gives the other one the same: as a
  fade out plays its curve backwards, the same curve and length make the crossfade symmetric. Each fade has a fade
  display and a Curve Type field next to its shape (p. 390), as in the fade dialog: a dashed vertical line marks its
  splice point, and the curve and faded waveform stretch around it as they play; OK sends the points and splice points
  shown, As Default and Save Preset keep them, Recall Default and a preset show their own, a shape chosen drops the
  points, and with Symmetric Fades on the points drawn in and splice points moved in one display are the other's too.
  Nudge (pp. 390-393) moves the crossfade's area, where its events overlap, by the nudge range (1 or 10 samples, 1, 10
  or 100 ms), each press one `crossfade.nudge`: in Move Fade mode, the fade out's buttons move the end of the fading
  out event and the fade in's buttons the start of the fading in one, both with Symmetric Fades on, while the audio
  stays where it is (`move` `fadeOut`, `fadeIn`, `fade`); in Move Audio mode, the fade in's buttons move the fading in
  event with its audio, and the fading out event's end with it so that the area keeps its size (`audio`), with the
  audio after it on its lane as the chaining mode says: None, Until Gap (up to the next gap) or Until End, its events
  and, when it is in no audio part, the track's audio parts there (p. 391). The fade out's audio can't move. A nudge
  the events can't follow, as far as their clips reach and unlocked, or that would end the crossfade is refused; fades
  longer than the overlap get shorter. A length field that showed the crossfade's length shows the new one. Cancel
  drops what the fields changed, not the nudges: they are edits of their own, which Undo takes back one at a time.
  The crossfade display above the fade displays (`<crossfadedisplay>`, [widgets.md](widgets.md), p. 389) shows both
  events in one display: the event fading out up to the end of the crossfade area and the event fading in from its
  start, each as it is in a lighter shade and as its fade plays it, over the area where they overlap, which is
  shaded, with the two fades' curves over them (with their points, as the fade displays have them). Each fade's
  splice point is a dashed line with a handle at its top, the visual Overlap control (p. 392): a drag of a handle
  along its fade's stretch is an edit of that fade's Overlap field, with the same links (Symmetric Fades, equal gain
  and equal power move both), the Splice Point Offset and the other displays following. The view is a stretch of the
  project, in project samples: Zoom In and Zoom Out change its width around its middle (from 32 samples to 64 times
  the area), the arrows scroll it by a quarter of its width, and Zoom to Fade (p. 391) fits it to the area with half
  its length of the events on each side, as it does when the editor opens. With Auto Zoom on, which it is at first,
  every nudge, length change, preset or recalled default fits the view again, so the area stays centered; with it
  off the view stays where it is. The waveforms are read again for the part in view, so they get finer when zoomed
  in.
  Each fade has four handles in the display (pp. 393-395), squares on its curve: the splice point's at the top of its
  dashed line (above), the length handle at the top at the far end of the fade's stretch (the fade out's start, the
  fade in's end), the resize handle at the bottom where the area's edge is (the fade out's end, the fade in's start)
  and the middle handle on the curve at its splice point. A press grabs the nearest within 6 dp. A drag of a length
  handle is an edit of that fade's Length field, as far as the overlap and down to 0.1 ms, with the splice point
  staying where it is in the project (its Overlap field follows); with Symmetric Fades both lengths and splice points
  change, and in equal gain and equal power the splice points are shared as everywhere. The view stays where it is
  until the drop, where Auto Zoom fits it. The resize and middle handles follow the mouse and act on the drop, as
  `crossfade.nudge`, which Cancel doesn't take back: the resize handle moves the end of the event fading out (the fade
  out's) or the start of the event fading in (the fade in's), so the area gets shorter or, as far as the clips reach,
  longer, and the splice points move with it as fractions of their fades, with Symmetric Fades both ends the same
  amount opposite ways in one undo step; the middle handle moves the fade, the whole area in equal gain, equal power
  and with Symmetric Fades, otherwise only that fade's end of it (`fade`, `fadeOut` or `fadeIn`). A move the events
  can't follow is refused with the reason in the dialog.
  Previous and Next (Select Crossfade, p. 392) show the track's neighbouring crossfade, by where the event fading in
  starts, in the editor as it opens, so what the fields changed is dropped but not the nudges, and are disabled at the
  first and last one. With Project Selection Follows Fade on, the project window selects the new crossfade's two
  events (`gnubase.ui.selectInProject`). The Fade Out Volume and Fade In Volume fields (p. 390) show the two events'
  volumes in dB, and OK sets those that were edited with `audioEvent.set`, from -144 to 6, in one undo step with the
  crossfade, as the volume handles do ([volume-curves.md](volume-curves.md)). The Volume slider next to the Select
  Crossfade buttons (p. 392) is the audition's level (`audition.start`'s `level`, 0 to 1) for the three Play buttons.
- **Auto Fades dialog** (`resources/ui/auto-fades.rml`, pp. 396-397): Project > Auto Fades Settings (`project.autoFades`) for the project, the track list's context menu (`track.autoFades`) for the first selected audio track (other selected tracks don't count), with Use Project Settings. One dialog at a time (`AppUi::openOnce`): a second request brings the open one to the front. Auto fade in, fade out and crossfades, the length, the curves and the crossfades' mode, sent with `autoFades.set`.

The dialogs are documents with Lua that reads what they edit when they show (the attributes the display or `app::AppUi`
set: `events`, `from` and `to`, `track`) and send it with the engine's commands. Their lengths show to 0.1 ms; a length
left as shown keeps the exact length it stands for. Behind the curve, each fade display shows the waveform of its fade's
stretch (pp. 386, 389): as it is in a lighter shade, and as the fade plays it over that, which follows the curve while
points are drawn (the `peaks` attribute of `<fadedisplay>`, from `media.peaks` through `resources/ui/fade-waves.lua`,
the channels in one). The fade dialog shows the first event's, the fade in's stretch from its start and the fade out's
up to its end with the lengths the fields show; the crossfade editor the fade out's of the event fading out, up to its
end, and the fade in's of the event fading in, from its start, up to the overlap, again after a nudge. The stretches are
in the event's clip frames (a warped event's fade frames scaled by its length over its `fadeRoom`), whatever the file's
sample rate; peaks still being made show when they are (`media.peaksReady`, until the dialog closes). Not here yet:
Auto-Scroll and Use Pre-roll and Use Post-roll with their amounts (p. 392), the Simple Crossfade Editor preference
(p. 389), and clip fades through offline processing (#141).

## Presets

Fade presets and crossfade presets belong to the user, not to the project: each kind is kept in a settings file of
its own (`fade-presets.json`, `crossfade-presets.json`) by the library that keeps the rule presets
(`engine::RulePresets`, `src/engine/rulepresets.h`), so they come back when GNUbase starts again, and saving one keeps
what another GNUbase process saved meanwhile. There are no factory presets. `fade.presets`, `fade.savePreset` and
`fade.removePreset` keep the fade dialog's fades (`fades`: `fadeIn` and `fadeOut`, each a shape, points and
interpolation if it is drawn with points, and a length in seconds, as `editing.defaultFadeIn` has them);
`crossfade.presets`, `crossfade.savePreset` and `crossfade.removePreset` keep the crossfade editor's settings
(`crossfade`: mode, curves, splice points and length in seconds, as `editing.defaultCrossfade` has them). Saving a
name that is there replaces that preset. `fade.presetsChanged` and `crossfade.presetsChanged` announce the presets'
names.

## DAWproject

- A warped event's fades fit into its `fadeRoom` from `project.get` ([warp.md](warp.md)), which the fade handles and
  the fade editor dialog keep them within, instead of its length.
- Fade lengths are written to `project.xml` as the clips' `fadeInTime` and `fadeOutTime` in seconds, a crossfade that
  plays as the fades of its two events (one that rests writes the events' own fades); shapes, curves drawn with points,
  crossfade modes and splice points, clip fades and auto fade settings live in `gnubase.json`. A project from another
  application, or one without a valid `gnubase.json`, gets linear fades from these attributes, in seconds or beats, each
  clip only its own; where an event starts inside the one before it and ends after it, and both have a fade at the ends
  that meet, the two fades become an equal gain crossfade.

## Tests
`tests/fade_tests.cpp` covers the curves, the fades of events and clips, `crossfade.set` with shapes, points and splice
points, `crossfade.remove`, the default crossfade, auto fades, `range.fades`, `event.crossfade`, `event.removeFades`,
`crossfade.nudge` and the preset libraries, in unit tests and in offline renders through the dummy device, sample by
sample and for several block sizes. Its crossfade splice point tests check what `crossfade.set` keeps, validates, undoes
and saves with the project, that equal gain and equal power give the fade out the fade in's and refuse a different one,
and render equal and different splice points for fades over the whole overlap and shorter ones, with mirrored curves
still adding up to 1 and equal gain and equal power with a splice point off the middle. `tests/fades_ui_tests.cpp`
drives the fade dialog, the crossfade editor, the auto fades dialog and their As Default buttons through the automation
API; its crossfade editor splice point tests check the Overlap fields, the Splice Point Offset, the dashed splice lines
and the curves and faded waveforms stretched around them, exact splice points kept when OK changes nothing, and As
Default and the presets keeping them; its crossfade display tests check both events' waveforms, area and curves, the
zoom buttons, Zoom to Fade and Auto Zoom after nudges, the dialog's height, and the splice point handles' drags against
the Overlap fields, in equal gain and custom modes, and the other curve following a drag in equal gain mode before the
button is released. Further crossfade display tests drag the length handles (Length and Overlap fields, Symmetric Fades,
what OK sends, the limits), the resize and middle handles (the events' ends and starts, Symmetric Fades as one undo
step, a refused move), and test the Select Crossfade buttons with Project Selection Follows Fade, the Volume fields
(sent with OK, out of range refused) and the audition level. The pixel under the mouse is 20 to 40 samples wide, so they
compare positions with a margin of a pixel or two.
