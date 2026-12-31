# Tempo detection and tempo from MIDI

Making the tempo track follow freely played material: detecting the beats of an audio event or a MIDI part, and
calculating the tempo from MIDI notes tapped along with it (#158, reference manual pp. 1130-1131, 1459-1461). The tempo
track itself is [tempo-track.md](tempo-track.md)'s, the hitpoints that audio detection starts from
[hitpoints.md](hitpoints.md)'s.

## Beat tracking

`analysis::PulseDetector` (`src/engine/analysis/tempodetect.h`) hears where sounds start (pulses: seconds and a weight):
the onsets that hitpoint detection finds, weighed by their peaks, and where none of those is within 50 ms, sounds that
only the spectrum shows, such as legato notes of bowed strings (#1863): the peaks of the spectral flux (how much the
compressed magnitudes of 40 ms windows rise, every 10 ms) that stand out from the half second around them. They weigh
half as much as the average onset.

`analysis::detectBeats` finds the beats in them, whose tempo may change:

1. The pulses make an onset envelope at 200 frames per second, blurred by a Gaussian of 10 ms and scaled to a standard
   deviation of 1.
2. Every half second, the autocorrelation of the 8 seconds around (of an envelope blurred by 25 ms) over lags of 40 to
   240 BPM says how well each beat period fits there: what it has within 6 % of the period, as playing wavers, weighted
   by a log-Gaussian of one octave around 120 BPM. The path through these estimates that fits best while its tempo changes
   little from one to the next (Viterbi) gives the period at each time.
3. Dynamic programming (D. Ellis, "Beat Tracking by Dynamic Programming", 2007) finds the beats: each frame scores its
   envelope plus the best score of a beat half a period to two periods before, less 25 times the squared log of how
   far that gap is from the period there. The beats run back from the best frame in the last period.
4. A beat within an eighth of a beat of a pulse moves onto it, so a steady performance gives exact tempos; the beats
   before the first such beat and after the last are left out.
5. The level an ear hears (#1863): the periods twice as short and twice as long, tracked the same way, give the levels
   the same sounds can make, and of them the one the sounds fit is the beats. Twice as fast when the sounds halfway
   between the beats stand out from about two thirds of those on them and not as much as those, and the sounds two
   thirds of the way between the faster beats of that level are there too (fast swing, whose every beat carries a sound
   and whose eighths are swung), which only a tempo up to 180 BPM allows. Half as fast when nearly every beat has a
   sound under it but not all, those without scattered over the material rather than in a stretch of them without any
   (a break), with the sounds on the level and none between it, so that a level where every one of them has a sound is
   heard instead (a slow phrase at its beats rather than at its eighths), and with the sounds two beats from a beat
   without one at most 0.85 of the weight of those one beat from it, which is what the weaker offbeats around a
   phrase's beats give, so that quarters that rest now and then, of one weight all around them, keep their tempo, from
   60 BPM. Either keeps the level between 60 and 180 BPM, and beats kept say which level it is, so the detection goes
   on in it.

Beats to keep (`kept`), such as those up to one corrected by hand, stay as they are, and the detection goes on after
the last one: every beat follows from it, the tempo is sought around that of the last beats kept rather than around 120
BPM, and loud sounds count no more than others, as the listener knows better which of them are the beats.

The detection uses no other thread, and gives the same beats whatever blocks the audio comes in.

### How accurate it is

`tests/tempoaccuracy_tests.cpp` scores it on 14 performances of half a minute, synthesized with beats known to the sample:
the F-measure of the beats found within 70 ms. The first algorithm (#158) had one period for all of the material and
only the onsets of hitpoint detection.

| Material | First algorithm | Now |
|---|---|---|
| Steady: drums at 138 BPM, syncopated ones at 92 BPM | 1.00 | 1.00 |
| Changing: drums from 88 to 132, 160 to 95 and at once from 100 to 144 BPM | 0.70 | 1.00 |
| Rubato: plucked phrases whose tempo sways by a quarter, hands 8 ms apart | 0.60 | 0.99 |
| Swing at 112 and 168 BPM | 0.83 | 1.00 |
| Sparse: fewer than two of three beats sound | 1.00 | 1.00 |
| No percussion: legato strings at 76 and 108 BPM | 0.07 | 0.99 |

Before the level was chosen (#1863), it heard the fast swing at every other beat and one rubato phrase at its eighths, the
two cases that the level rule above gets right; what Multiply by 2 and Divide by 2 are for is material where the listener
hears another level than it does. What the rule still cannot tell apart: eighths between the beats that stand as loud as
those on them are heard as eighths unless other sounds lie two thirds of the way between the faster beats, so a swing
that fills every other beat only halfway is left at the tempo of its periods, where Multiply by 2 brings it right; and
eighths whose beat rests together with the eighth after it leave the stronger beats two beats from the beats without a
sound, which the halving does not take for a phrase's offbeats: such a piece is left at the tempo of its eighths, where
Divide by 2 brings it right. What the halving takes for a slow phrase's eighths is loud and soft beats in turn, with some
of the soft ones missing. A level where every beat carries a sound is never moved.

`rescaleBeats` makes beats a factor as fast (a beat between each two for 2, every other one for 0.5, 4/3 and 3/4 by
interpolating between them) and moves them by half a beat (offbeat); `smoothBeats` puts them on the straight line that
fits them best, one steady tempo. Everything runs on the command thread.

## Engine

- **`tempo.detect`** (Tempo Detection, pp. 1460-1461) takes an audio event or a MIDI part (`event`) of 7 seconds or
  more. An audio event's pulses are what `PulseDetector` hears in its clip's section; a MIDI part's are its notes, weighed
  by velocity. First, every musical track that holds events, parts,
  markers or automation becomes linear (`track.set`), so that nothing moves in time while the tempo changes, as the
  reference manual says, and the tempo events inside the event, but the first, go: what an earlier detection made. Then
  the beats, a quarter apart, go on the tempo track (below). `factor` (Multiply by 2, Divide by 2, Multiply by 4/3 and
  by 3/4), `offbeat` (Offbeat Correction) and `smooth` (Smooth Tempo) change the beats first; `reset` (Reset the
  analysis result) only removes the tempo events inside the event, in the tempo track's own ticks also while it is
  inactive. Audio in musical mode is refused, as the reference manual says (p. 1460). Each call is one undo step,
  "Detect tempo". `keep` names beats that stay (above), as project samples; the factor, Offbeat Correction and Smooth
  Tempo then change them too. It returns the beats' `positions`.
- **`tempo.detectBeats`**, a query, finds the beats that `tempo.detect` would with the same parameters and changes
  nothing. It also returns the `sounds` they were found from.
- **`tempo.fromMidi`** (Calculate Tempo from MIDI Events, pp. 1130, 1459-1460) takes MIDI parts (`parts`) and the selected
  notes among them (`notes`, all without), `distance`, the Distance of Notes in ticks (a quarter by default), and
  `beginAtBarStart`. Notes that start within 30 ms of each other are one tap, such as a chord. One undo step, "Calculate
  tempo from MIDI". Notes on linear tracks keep their time, those on musical tracks follow the new tempo: the reference
  manual records the taps on a linear track (p. 1459).
- **Onto the tempo track** (`followBeats` in `tempo.cpp`): the first beat keeps its position under the tempo playing,
  and a step tempo event at each beat but the last, `distance` after the one before with the tempo that reaches the next
  beat in time, replaces the tempo events from the first beat to the last; the last tempo holds after it, and a step
  event at the last beat starts a ramp that follows, so the last beat keeps its time too. Beats before
  the project start don't count. With `beginAtBarStart` the first beat moves to the nearest bar start after the project
  start, and a tempo event at the start of the bar before puts the bar start at the beat's time (an error if that tempo
  would be outside 1-999 BPM). Both commands make the tempo track active, whose events then come from the tempo the
  project played (a fixed tempo's one, in fixed tempo mode, as `tempo.import` replaces them), and report the tempo as
  `tempo.changed` does.

## UI

- **Project > Tempo Track > Tempo Detection...** (`tempo.detection`) opens `resources/ui/tempo-detection.rml` for the
  first selected audio event, or else MIDI part, in the project window. It shows the beats (`.td-beat`,
  `tempo.detectBeats`) over the event's waveform, or the part's notes, before anything changes; more than 30 seconds
  scroll. Dragging a beat, which sticks to a sound within 6 pixels, corrects it: it and those before it stay (`.kept`)
  and those after it are detected again from there. `#tempo-detection-apply` applies the beats shown
  (`tempo.detect`), `#tempo-detection-analyze` detects afresh, without the corrections,
  `#tempo-detection-double`, `-halve`, `-four-thirds` and `-three-quarters` multiply the factor, `-offbeat` and
  `-smooth` switch Offbeat Correction and Smooth Tempo on and off, `.checked` while on, each applying at once;
  `#tempo-detection-reset` resets. Close or Escape closes it. The document's Lua does all of this through the engine
  API.
- **MIDI > Functions > Calculate Tempo from MIDI Events...** (`midi.calculateTempo`, a new MIDI menu) opens
  `resources/ui/calculate-tempo.rml` for the selected MIDI parts, or from an editor those it edits (#2899): `select#calculate-tempo-distance` (whole to sixteenth
  notes, triplets and dotted values, a quarter first) and `#calculate-tempo-bar-start`; OK sends `tempo.fromMidi`.

## Not yet

Real recordings with beats checked by hand in the accuracy test's set (#1863); the Tempo Detection panel as a panel that
stays open, its event name and the direction of reanalysis buttons for correcting the curve by hand (a corrected beat
detects forwards only), time signature events from the analysis and resetting the tempo the first event had
before (Edit > Undo does, as the reference manual recommends), detecting the tempo of a range or a whole project,
Set Tempo from Event (p. 1457, which needs the musical definition of clips, #144), the selected notes of a MIDI editor in
Calculate Tempo from MIDI Events (the engine takes `notes`), and ramps between the calculated tempo events.

## Tests

`tests/tempodetection_tests.cpp`: detection accuracy on material whose beats are known: pulses at a steady 97 BPM with
quieter offbeats, drifting from 100 to 125 BPM and at 120 BPM played up to 8 ms off with rests (every beat found, on the
pulses or within 20 ms); a synthesized drum loop at 104 BPM, 48 kHz (every tempo event within 0.5 BPM, the kicks on the
beats within 5 ms) and one speeding up from 92 to 108 BPM after half a second of silence (every beat within 5 ms);
rescaling and smoothing; the factors, offbeat correction, smoothing, detecting again, reset and undo, tracks becoming
linear, MIDI parts and parts shorter than 7 seconds, audio in musical mode, reset with an inactive tempo track;
`tempo.fromMidi` with quarters and eighths, selected notes, Begin at Bar Start and its errors, a ramp after the notes,
notes keeping their time; `tempo.detectBeats` and going on from beats kept. `tests/tempoaccuracy_tests.cpp`: the
accuracy above with a least score per kind of material, the tempo of the material rather than twice or half of it for
each of the 14 performances, the level staying where beats kept put it, the same beats from other block sizes, and the
level of material the rule was not fitted to: eighths at 0.5 to 0.9 of the beats' weight from 60 to 180 BPM, with a
break of five seconds and with rests on every sixth and eighth beat, each at its own tempo or at the one the periods
fit before the rule, which is what the detection heard before the level was chosen; and quarters of one weight with
nothing between them from 124 to 150 BPM, without rests, with every sixth beat resting, with every eighth, and with
the rests of a fixed series, each at its own tempo.
`tests/tempotrack_ui_tests.cpp` drives both dialogs in the app, with the switches' state and a beat dragged elsewhere.
