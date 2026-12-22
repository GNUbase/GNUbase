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

All events that play the clip hear its processing, shared copies included. Locked events or parts and frozen tracks
refuse it. Processes keep the clip's length, so events, regions, hitpoints, fades and warp stay where they are.

| Command | What it does | Reference |
|---|---|---|
| `clip.addProcess` | Adds a process of a `type`, with its `settings`, the section `start` to `end` in clip frames (default: the whole clip) and the `index` it takes in the stack (default: the end) | pp. 580-581 |
| `clip.setProcess` | Changes its `settings`, its section, or `bypass`, which plays the clip without it | pp. 586-587 |
| `clip.removeProcess` | Removes one process, or with `all` every one | p. 587 |
| `clip.moveProcess` | Moves a process to another `index` | p. 587 |
| `clip.makeProcessingPermanent` | The rendered file is the clip's for good: the processes and `sourceMedia` go. Unless another clip uses the source, it stays in the pool only until the project closes, and saved projects leave it out | pp. 588-589 |

Each of the first four returns a job whose result has `clip`, `media` and `processes`. The clip's JSON (`project.get`,
`clip.changed`) has `sourceMedia` and `processes`, each with `id`, `type`, `bypass`, `start`, `end` and `settings`.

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
| `pitchShift` | `semitones`, `cents`, `timeCorrection` (only `true`: the clip keeps its length), `preset` (a stretch preset, `quality`), `formants` | pp. 592-594 |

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
- Processing a clip for one event only (New Version of a shared copy), a selection range over several events, favorites
  and batches, Auto Apply and Audition.
- The offline processing window and its key commands.

## Tests

`tests/offlineprocessing_tests.cpp` checks the engine: every built-in process, the refusals, job cancellation and a
stale revision, making processing permanent with undo, saving and loading the stack with `pool.removeUnused` keeping the
source, processes left out of a project file with warnings and new ids, sections and envelope points moving with
`media.conform` and `media.relinkResampled`, relinking a source to another length refused, and `media.removeMissing`
removing a processed clip whose source is missing. It also checks that saved projects and backups leave out the
replaced renderings, and the source after the processing was made permanent, also in a loaded project (#2831).
