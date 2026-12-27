# Bounce Selection

New audio files from the selected audio events and audio parts (#2871, reference manual pp. 227, 246): a file with only
what an event plays, one continuous event from the takes of a comp, or an audio part as one event. Render in place
([render-in-place.md](render-in-place.md)) renders a track through its channel onto a new track instead; bouncing leaves
the channel out.

## Engine command

`event.bounce` (`src/engine/document/bounce.cpp`) takes `events`, the ids of audio events and audio parts, and
`replace`, and returns a cancellable job. Its result has the new `events`, `media` and `clips`.

- **Files.** Events of one track that overlap or follow each other make one file; any other event makes one of its own.
  Each event is in its file from where to where it plays among all of its track's events: the pieces of a split end
  where the next one starts, at any sample rate (`eventPlaces` in `src/engine/audio/playback.h`). An audio part makes
  one file, from the part's start to its end, of what it shows of its events. Where the first piece of a split plays up
  to a clip frame past its part's end, up to the next piece, the file goes on to there; if only the event is bounced,
  the part it stays in gets that long. The files are 32-bit float WAV files at the project's sample rate in the
  project's media folder, with one channel for mono clips, two for stereo clips and the track's channels for others.
- **What is in them:** what plays on the track before its pre section and plugin slots: the events' fades, volume,
  volume curve, phase, warping and transposition, the crossfades between them and their auto fades. The channel's
  plugins, strip, fader, pan, automation and delay still play on the new event. The original files are never written.
- **Replace.** The new event takes the place of the events or the part: their start, name and color, the lane and the
  place in the stack of the one in front, and the part's or the first event's group (`event.group`). A part's event is
  in no part, one event of a part stays in it. The first snap point set among the events stays where it is (p. 626).
  Undo brings the events back. Without `replace`, only the clips go into the pool.
- **Bit-identical**, except where a crossfade stays live (below). The render is `mixdown.export`'s, from the point
  `source`, of a private copy of the project with only these events, so playback of the new event gives the samples that
  the events gave. The new clip remembers that its file has the fades at its ends (`fadedIn`, `fadedOut`), so that no
  auto fade goes on top of them; a piece split off gets one at its new end, and so does an end that an edit in the
  sample editor changes.
- **Events that stay.** Where the group overlaps an event that isn't bounced and they crossfade, by a crossfade or by
  the auto crossfades, the fade at that end stays live: it is the new event's, with the crossfade, and not in the file.
  There the samples can differ from the original's by rounding, as the file already has the event's volume.
- **Pieces of a split that stay.** Playback joins the pieces of a split only while they play the same clip. Of a clip at
  another sample rate than the project's, a piece before a bounced one gets the clip frames that rounding leaves it
  short of, and its audio part reaches as far, so that no sample between them is silent, and a piece after a bounced one
  plays as if the bounced one were deleted: from its own frame, up to a sample off.
- **Shared copies.** An event bounced in a shared copy of an audio part is bounced in all its copies, as any edit of
  their events is.
- **Muted events.** Bounced on their own (or with other muted ones) they make a muted event with their audio; one among
  events that play is silent in the file, as it plays.
- **Transposition.** The file has it. The new event's root key is the project's if its first event had one, and with
  transpose events it is independent of global transposition, so nothing is applied twice.

The command is refused for disabled and frozen tracks, with `replace` for locked events, parts and tracks, and for
whatever `mixdown.export` is refused for, such as no audio device. With `replace` the job fails if the project changed
while it ran, as the other jobs that change events do. A failed or cancelled job removes its files. The job ends with
the internal command `event.finishBounce`, the one undo step.

## In the UI

Audio > Bounce Selection... (`audio.bounceSelection`) for the selected audio events and parts opens a question
(`resources/ui/bounce-selection.rml`): Replace, No or Cancel. The render's progress shows as for the other renders, with
Cancel. After Replace the new events are selected.

Not here yet: the preference that answers the question for good (p. 1597), and bouncing a selection range in the sample
editor (p. 294) and regions in the pool (p. 756).

## Tests

- `tests/bounce_tests.cpp`: a replaced event, comped takes and a part render bit-identically to what they replaced, with
  mono, stereo and 44.1 kHz clips, own and auto fades, also after loading the saved project; the pieces of a split,
  together and one alone, also with the first one in an audio part; events that their part cuts; shared copies of a
  part; sample edits of a bounced clip; undo; the pool without `replace`; the group; crossfades with events that stay;
  root keys and transpose events; muted parts; what is refused; cancelled and overtaken jobs.
- `tests/bounce_ui_tests.cpp`: the menu item, the three answers, the selection afterwards and the progress dialog's
  Cancel.
