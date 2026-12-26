# Offline processing

Non-destructive offline processing of clips (#141, reference manual pp. 575-598): a stack of built-in audio processes
per clip that can be changed, bypassed, reordered and removed at any time, while the original audio file is never
written.

## How it works

A clip with processes has two media files: `sourceMedia`, the file the processes apply to, and `media`, the 32-bit float
WAV file they render, which is what the clip's events play. A clip without processes has `sourceMedia` 0 and plays its
original `media`. Removing the last process points `media` at the source again, so **the original audio comes back bit
for bit**. Every change of the stack renders the whole stack again from the source, so the order of the processes is the
order in which they act on the audio.

The rendering is a cancellable job (`clip.process`) that writes into the project's media folder (the folder of
recordings for a project without a file) and ends with the internal edit `clip.applyProcessing`, one undo step. It fails
if the project changed while it ran. An undo brings the earlier stack and the earlier rendered file back without
rendering. The source file stays in the pool, also when `pool.removeUnused` runs, and is saved, backed up and archived
with the project like any media file. Saved projects and backups leave out the renderings the stack has replaced, and
the source after the processing was made permanent, unless a clip still uses them ([project-files.md](project-files.md),
#2831).

All events that play the clip hear its processing, shared copies included, unless one event gets a new version of the
clip (below). Locked events or parts and frozen tracks that play the clip refuse it; for a new version only the event's
own lock, part and track count. Processes keep the clip's length, so events, regions, hitpoints, fades and warp stay
where they are.

| Command | What it does | Reference |
|---|---|---|
| `clip.addProcess` | Adds a process of a `type`, with its `settings`, the section `start` to `end` in clip frames (default: the whole clip) and the `index` it takes in the stack (default: the end) | pp. 580-581 |
| `clip.setProcess` | Changes its `settings`, its section, or `bypass`, which plays the clip without it | pp. 586-587 |
| `clip.removeProcess` | Removes one process, or with `all` every one | p. 587 |
| `clip.moveProcess` | Moves a process to another `index` | p. 587 |
| `clip.makeProcessingPermanent` | The rendered file is the clip's for good: the processes and `sourceMedia` go. Unless another clip uses the source, it stays in the pool only until the project closes, and saved projects leave it out | pp. 588-589 |

Each of the first four returns a job whose result has `clip`, `media` and `processes`. The clip's JSON (`project.get`,
`clip.changed`) has `sourceMedia` and `processes`, each with `id`, `type`, `bypass`, `start`, `end` and `settings`.

## One event of a shared clip

The first four commands take either the `clip`, whose processing all its users hear, or an audio `event` that plays it.
With an event, `sharedCopies` says what happens to the other users of the clip (#2870, reference manual pp. 387-388,
575), as in `sampleEditor.process` ([sample-editor.md](sample-editor.md)):

- `newVersion` gives the event a new version of the clip with the changed processes, in the same undo step. The new clip
  has regions and processes with IDs of its own and is the job result's `clip`; the other users keep the old one and
  its audio, bit for bit. Only the event's own lock, part and track can refuse it. In a shared copy of an audio part,
  the event's counterparts in the other copies get the new version too, as those parts stay alike, also in a locked
  part or on a frozen track.
- `all` processes the clip for all its users, as with `clip`.

Without `sharedCopies` the command fails with "choose sharedCopies: newVersion or all" while another event (those of
inactive track versions included), a sampler track or a drum pad uses the clip. An event that is the clip's only user
needs no choice.

## Processes

| Type | Settings (default) | Reference |
|---|---|---|
| `gain` | `gain` in dB, -50 to 20 (0) | p. 590 |
| `normalize` | `mode` `peak` or `loudness`; `level` in dBFS, -50 to 0 (0), or in LUFS, -34 to 0 (-23). Loudness leaves audio shorter than 0.4 s as it is, as the manual says | p. 591 |
| `reverse` | none | p. 595 |
| `silence` | none | p. 595 |
| `fadeIn`, `fadeOut` | `shape`, a fade shape name (`linear`); the fade spans the section | p. 590 |
| `invertPhase` | `channels` `all`, `left` or `right` (`all`) | p. 591 |
| `dcOffset` | none: subtracts the section's mean from every channel | p. 594 |
| `envelope` | `points`: `position` (clip frame), `volume` (dB, -144 to 20) and `curve` (-1 to 1) for each, as an event's volume curve | p. 589 |
| `stereoFlip` | `mode`: `flipLeftRight`, `leftToStereo`, `rightToStereo`, `merge` (the mean of both) or `subtract` (half of right minus left, on both) | p. 595 |
| `pitchShift` | `semitones`, `cents`, `timeCorrection` (only `true`: the clip keeps its length), `preset` (a stretch preset, `quality`), `formants`, `window`, `smear`, `formantShift` ([time-stretch.md](../time-stretch.md#the-spectral-presets)) | pp. 592-594 |

## In the UI

Audio > Processes (#2867) applies the processes above except `envelope`, and Audio > Remove Processing takes every
process of the selected clips away. `src/app/appaudioprocesses.cpp` finds what they work on:

| Where the command runs | What it processes |
|---|---|
| The project window | The selected audio events, each on the section of its clip that it plays |
| The audio part editor, while it has the focus | Its selected events, the same way |
| The pool, while it has the focus | The selected clips as a whole |
| The sample editor, Process section > Processes | The selection range, or without one the event's section |

An event's offset and length are frames of its source, warped or not, so a warped event processes the source frames it
plays. Sections of a clip that overlap, as those of shared copies do, are processed once, as one section.

When something outside the selection uses a selected event's clip too (another event, a sampler track or a drum pad, by
`pool.get`'s `used`), the dialog asks before it processes anything (#2870, pp. 387-388, 575): New Version gives each
selected event of such a clip a version of its own (`sharedCopies` `newVersion`), Continue processes the clip for all its
users, Cancel changes nothing. While it asks, the dialog names the first such clip and hides the settings. One answer
counts for all selected events, and Remove Processing asks the same way. Clips selected in the pool are processed for
all their users without a question.

| UI command | What it does |
|---|---|
| `audio.processFadeIn`, `audio.processFadeOut` | Asks for the curve shape |
| `audio.processGain` | Asks for the gain |
| `audio.processInvertPhase` | Asks for the channels; applies at once when every clip is mono (p. 591) |
| `audio.processNormalize` | Asks for the peak level or the loudness |
| `audio.processPitchShift` | Asks for semitones, cents, the preset, Keep Formants, the formant shift, and the spectral presets' window and smear |
| `audio.processStereoFlip` | Asks for the mode; enabled when every clip is stereo |
| `audio.processRemoveDcOffset`, `audio.processReverse`, `audio.processSilence` | Applies at once |
| `audio.removeProcessing` | `clip.removeProcess` with `all` for each processed clip |
| `audio.makeProcessingPermanent` | `clip.makeProcessingPermanent` for each processed clip, as one undo step |

They are disabled without a selection they apply to, the last two also without a processed clip in it. All but the last
open one modal dialog, `resources/ui/audio-process.rml`, whose settings start with those last used for the process
(p. 576). It runs one job after the other, because a job fails when the project changes while it runs, and closes when
all are done. Each section is an undo step of its own. The dialog shows the clip's name, "(1 of 2)" with several
sections, and the job's progress. Cancel, or closing the dialog, cancels the running job; the sections done before stay
processed. When a job fails or the engine refuses one, for example for a locked event or a frozen track, the dialog
shows why and stops there; OK goes on with that section.

Make Processing Permanent asks nothing first: the reference warns there because it can't undo it, GNUbase can.

```
#audio-process                  audio-process.rml, attributes process, events or clips, and start and end
  #audio-process-title          the process
  #audio-process-clip           the clip processed, and "(1 of 2)" with several sections
  #audio-process-fields         a .field per setting: #audio-process-shape, -gain, -channels, -mode, -peak, -loudness,
                                -semitones, -cents, -preset, -formants,
                                -formantShift, -window, -smear
  #audio-process-question       New Version or Continue, shown while the dialog has the class asking
  #audio-process-message        the progress, or why it failed
  #audio-process-cancel, #audio-process-ok
  #audio-process-new-version, #audio-process-continue   in the place of OK while it asks
```

## Other edits and files

- `track.splitToMono` gives the mono clips no processes and no source: their files are split from the processed audio.
- A minimized backup cuts neither a processed clip's rendered file nor a clip's source file, since processing renders
  from the whole source.
- `media.conform` and `media.relinkResampled` move each process's section and envelope points to the new sample frames,
  and clamp sections to the new file length. Relinking a processed clip's source file to one of another length or
  sample rate than its rendered file is refused, since the next render would change the clip's length.
- `media.removeMissing` removes a processed clip with its events when either its rendered file or its source file is
  missing.
- A project file loads without the processes this version doesn't know, whose section isn't within the clip, or whose
  settings don't fit the source's channels or length, with a warning for each; processes without an id get one after
  the highest id.

## Not yet

- Processes that change the clip's length: Resample, Time Stretch, and Pitch Shift without time correction. They need
  events, regions, hitpoints and warp to follow the new length.
- Pitch Shift's multi-shift and envelope modes (reference manual pp. 592-594).
- The envelope and fade curve types and presets (reference manual pp. 589-590).
- Plug-in effects, FX chain presets and insert effects as offline processes (they need the plug-in host, #64), with
  Tail and Extend Process Range.
- Sample editor edits (Cut, Paste, Draw) as processes of the stack: the sample editor's `sampleEditor.process` refuses a
  processed clip until its processing is made permanent.
- Processing a selection range over several events, favorites and batches, Auto Apply and Audition.
- The preference that answers New Version or Continue without asking (On Processing Shared Clips, reference manual
  p. 1597).
- The offline processing window with the process list, the envelope process in the UI, and their key commands.
- One undo step for a process applied to several clips.

## Tests

`tests/audioprocesses_ui_tests.cpp` drives the UI: Reverse and Normalize from the Audio menu on the part of the clip that
the event plays, with undo; the type, settings and section that each command sends; the last used settings; overlapping
sections processed once and several clips one after the other; progress and Cancel with a held job; the refusal for a
locked event and a frozen track; New Version, Continue and Cancel for a shared clip, also for several events, a drum
pad as the other user and Remove Processing; disabled items; Remove Processing and Make Processing Permanent with undo;
the sample
editor's range, and its edits after making the processing permanent; a warped event; the pool's clips and the audio part
editor's events. `tests/localizeddialogs_ui_tests.cpp` audits the dialog's text.

`tests/offlineprocessing_tests.cpp` checks the engine: every built-in process, the refusals, job cancellation and a
stale revision, making processing permanent with undo, saving and loading the stack with `pool.removeUnused` keeping the
source, processes left out of a project file with warnings and new ids, sections and envelope points moving with
`media.conform` and `media.relinkResampled`, relinking a source to another length refused, and `media.removeMissing`
removing a processed clip whose source is missing. It also checks that saved projects and backups leave out the
replaced renderings, and the source after the processing was made permanent, also in a loaded project (#2831),
and processing one event of a shared clip: a new version or all copies with undo and redo, sampler tracks and drum pads
as users, and locks (#2870).
