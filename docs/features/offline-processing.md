# Offline processing

Non-destructive offline processing of clips (#141, reference manual pp. 575-598): a stack of built-in audio processes
and plug-in effects per clip that can be changed, bypassed, reordered and removed at any time, while the original audio
file is never written. The sample editor's edits (Cut, Delete, Insert Silence, Paste and Draw) are processes of the
stack too ([sample-editor.md](sample-editor.md)).

## How it works

A clip with processes has two media files: `sourceMedia`, the file the processes apply to, and `media`, the 32-bit float
WAV file they render, which is what the clip's events play. A clip without processes has `sourceMedia` 0 and plays its
original `media`. Removing the last process points `media` at the source again, so **the original audio comes back bit
for bit**. A change that adds processes at the end starts from the file the clip plays and renders only the new ones;
any other change renders the whole stack from the source again, so the order of the processes is the order in which they
act on the audio.

The rendering is a cancellable job (`clip.process`) that writes into the project's media folder (the folder of
recordings for a project without a file) and ends with the internal edit `clip.applyProcessing`, one undo step. It fails
if the project changed while it ran. An undo brings the earlier stack and the earlier rendered file back without
rendering. The source file stays in the pool, also when `pool.removeUnused` runs, and is saved, backed up and archived
with the project like any media file. Saved projects and backups leave out the renderings the stack has replaced, and
the source after the processing was made permanent, unless a clip still uses them ([project-files.md](project-files.md),
#2831).

All events that play the clip hear its processing, shared copies included, unless one event gets a new version of the
clip (below). Locked events or parts and frozen tracks that play the clip refuse it; for a new version only the event's
own lock, part and track count.

## Processes that change the length

Resample, Time Stretch, Pitch Shift without time correction and the sample editor's Cut, Delete, Insert Silence and
Paste processes make the clip longer or shorter, which moves the audio behind them. A plug-in effect's tail mixes with
the audio behind its section and grows the clip only by the frames that go past its end; events that end at the clip's
end grow with it, and the audio in front of the old end keeps its warp, definition grid and markers, with a marker added
at the old end when the clip has markers so the new part follows one to one. What lies on the clip follows the audio
(`replaceClipMedia`, `src/engine/document/clipframes.h`, which the sample editor's edits use too): the offsets and
lengths of all events that play the clip, their fades, volume curves and snap points, and the clip's regions, hitpoints,
fades, snap point and warp markers. An event keeps its position and at least one frame; events after it on the track
stay where they are. Quantize origins go.

The clip's warp follows by where its audio is heard (`moveWarp`, `warp.h`, on the heard map `heardMap`): a warp marker's
position is a frame of the audio, but its target is where that audio plays, so targets move with the section as the
markers play it. Audio in front of a section plays as before. The definition grid goes with the audio too: its tempo
changes with the audio at the clip's end, and the beats around the ends of a section become edited beats where the audio
went. That tempo can leave the 1 to 999 BPM that `clip.setWarp` takes (120 BPM with a Time Stretch of 10 % is 1200), and
is kept as it is, so that it comes back.

When the process goes, or is bypassed, what lies on the clip goes back, with some limits: quantize origins stay gone,
and after a process that shortens the audio, positions return only to within its rounding, and hitpoints, regions and
warp markers that fell together are gone. An undo restores everything.

`OfflineFrames` (`offlineprocessing.h`) is the map between the source file's frames and the rendered file's. **A
process's section and an envelope's points are kept in frames of the source**, so a process stays on its audio whatever
happens to those before it: bypassing, moving or removing a Time Stretch changes no other process. Inside stretched
audio such a position can lie between two source frames (`250.5`), so that it still falls on the frame given, and in an
inserted silence a position also says which Insert Silence process it is in and how many frames into its silence it is
(`startSilence` and `endSilence` for a section, `positionSilence` for an envelope point). When that Insert Silence is
bypassed, removed or moved behind the process, the position stays on its source frame: a section that lies only in the
silence does nothing, and one that reaches out of it keeps its source part. When an earlier process takes a section
away, as a Delete before a Gain on the same range, that process does nothing.

- `clip.addProcess` takes `start`, `end` and envelope points in frames of the clip **as it plays now**, as events have
  them, and converts them.
- `clip.setProcess` takes them, and `project.get` and `clip.changed` give them, in frames of the **source**. The clip's
  JSON also has `clipStart` and `clipEnd` for each process, where its section is in the clip as it plays now, and
  `inputLength` and `outputLength`, how long the section is in the audio the process gets and after the process.

Without a process that changes the length, the two are the same.

A clip's last process can be an extension, a plug-in that edits the clip in its own editor
([extensions.md](extensions.md)); then the commands below but the last refuse the clip.

| Command | What it does | Reference |
|---|---|---|
| `clip.addProcess` | Adds a process of a `type`, with its `settings`, the section `start` to `end` in frames of the clip as it plays now (default: the whole clip, or with `event` the event's part of it), `extend` in milliseconds with `event` to widen that section on both sides within the clip, and the `index` it takes in the stack (default: the end) | pp. 580-581 |
| `clip.setProcess` | Changes its `settings`, its section in source frames, or `bypass`, which plays the clip without it | pp. 586-587 |
| `clip.removeProcess` | Removes one process, or with `all` every one | p. 587 |
| `clip.moveProcess` | Moves a process to another `index` | p. 587 |
| `clip.makeProcessingPermanent` | The rendered file is the clip's for good: the processes and `sourceMedia` go. Unless another clip uses the source, it stays in the pool only until the project closes, and saved projects leave it out | pp. 588-589 |

Each of the first four returns a job whose result has `clip`, `media` and `processes`. The clip's JSON (`project.get`,
`clip.changed`) has `sourceMedia` and `processes`, each with `id`, `type`, `bypass`, `start`, `end`, `clipStart`,
`clipEnd`, `inputLength`, `outputLength` and `settings`; a section inside an inserted silence also has `startSilence`
and `endSilence`, each `process` (the Insert Silence's id) and `offset` (frames into its silence), and an envelope
point inside one has `positionSilence` in the same form.

## One event of a shared clip

The first four commands take either the `clip`, whose processing all its users hear, or an audio `event` that plays it.
With an event, `sharedCopies` says what happens to the other users of the clip (#2870, reference manual pp. 387-388,
575), as in `sampleEditor.process` ([sample-editor.md](sample-editor.md)):

- `newVersion` gives the event a new version of the clip with the changed processes, in the same undo step. The new clip
  has regions and processes with IDs of its own and is the job result's `clip`; the other users keep the old one and
  its audio, bit for bit. Only the event's own lock, part and track can refuse it. In a shared copy of an audio part,
  the event's counterparts in the other copies get the new version too, as those parts stay alike, also in a locked
  part or on a frozen track. An event that is the clip's only user keeps the clip, which changes.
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
| `fadeIn`, `fadeOut` | `shape`, a fade shape name (`linear`), or `points` (`{position, gain}`, at most 64) and `interpolation` (`spline`, `dampedSpline` or `linear`), as an event's fade curve; the fade spans the section | p. 590 |
| `invertPhase` | `channels` `all`, `left` or `right` (`all`) | p. 591 |
| `dcOffset` | none: subtracts the section's mean from every channel | p. 594 |
| `envelope` | `points`: `position` (frame), `volume` (dB, -144 to 20) and `curve` (-1 to 1) for each, as an event's volume curve; `interpolation`: `linear` (the default, with each point's curve bend), `spline` or `dampedSpline`, through the points' gains | p. 589 |
| `stereoFlip` | `mode`: `flipLeftRight`, `leftToStereo`, `rightToStereo`, `merge` (the mean of both) or `subtract` (half of right minus left, on both) | p. 595 |
| `pitchShift` | `semitones`, `cents`, `timeCorrection` (`true` keeps the length, `false` changes it with the pitch, as another playback speed does), `preset` (a stretch preset, `quality`), `formants`, `window`, `smear` and `formantShift` ([time-stretch.md](../time-stretch.md#the-spectral-presets)), which count with time correction | pp. 592-594 |
| `resample` | `difference`: how much higher the new sample rate is, in percent of the file's, -90 to 900 (0). A higher one plays longer and lower | p. 595 |
| `timeStretch` | `ratio`: the new length in percent, 10 to 1000 (100); `preset` (`quality`) | pp. 596-597 |
| `cut`, `delete` | none: removes the section | p. 580 |
| `insertSilence` | `length`, frames to insert, and `sampleRate`; its section is empty at its position | pp. 580, 619-620 |
| `paste` | `media`: the id of a media file whose audio replaces the section, converted as `sampleEditor.process` converts the clipboard | p. 580 |
| `draw` | `channel`, `sampleRate`, `length` and `samples` (base64 of 32-bit little-endian floats): replaces one channel's samples | pp. 580, 634 |
| `plugin` | `plugin`: the id of an installed plug-in effect (see `plugins.get`), `name`, `state` (base64 of its saved state), `parameters`: `[{parameter, value}]` set on top of the state before the effect activates, and `tail`: milliseconds of tail the effect adds after its section, mixed with the audio behind it and growing the clip only by the frames that go past its end, 0 to 600000 (0), only for plug-in effects | pp. 580, 586 |

A `plugin` process renders its section through the plug-in in its host process (third-party plug-ins) or inside the
engine for a built-in one. Its latency is compensated by skipping the first frames it outputs, and its `parameters` are
set after its `state` and before it activates, so that effects that smooth them start with them. A `tail` adds that many
milliseconds of output after the section: it is mixed with the audio behind the section and only grows the clip by what
goes past its end; events that end at the clip's end grow with it. Only plug-in effects take one. With `clip.addProcess`
and an `event`, the section defaults to the part of the clip the event plays, and `extend` (milliseconds) widens it on
both sides as far as the clip goes (pp. 585-586); `extend` and a `tail` can't be used together.

A fade process's curve is drawn like an event's (`audioEvent.setFades`, [fades.md](fades.md)): its `points` go from
silence at 0 through the points to full volume at 1, gains from 0 to 1, and `interpolation` is `spline` (the default
with points), `dampedSpline` or `linear`; a shape without points drops them. A fade out plays the curve backwards. The
Envelope process takes the same curve types for its volume envelope (`interpolation`), or `linear` without it, which
keeps the points' `curve` bends as before. Both processes span the section they work on.

`sampleEditor.process` adds the sample editor's edits as these processes, after those the clip has, with the warp, grid,
event and fade rules of [sample-editor.md](sample-editor.md). Paste keeps its audio in a media file of the project, in
the pool's files and in saves, backups and archives; `media.remove` refuses it and `pool.remove` and `pool.removeUnused`
keep it while a process uses it, and `media.removeMissing` removes the clip when it is missing. Draw's samples are in
its settings. Copy only fills the clipboard and adds no process. A clip with an extension refuses sample editor edits
until `extension.remove`. A stack that leaves no audio, such as a Delete or Cut of the whole clip, is refused, and a
Delete or Cut removes events that lie inside its section as the sample editor does.

## Favorites

The offline processing window's favorites (reference manual pp. 578, 583-585) keep single processes or batches with
their settings globally, up to 36 on 4 banks (`0` to `3`), in the user setting `editing.offlineProcessingFavorites`.
`clip.favorites` lists them, each with its `id`, `bank`, `name` and `processes` (each a `type`, its `settings` and the
`sampleRate` an envelope's points are relative to); `clip.saveFavorite` adds one with `name`, `bank` and `processes`,
`clip.renameFavorite` renames one and `clip.removeFavorite` removes one, by `id`. They emit `settings.changed`. A
plug-in process may be saved even when its plug-in isn't installed on this computer: applying the favorite or batch
leaves it out. The sample editor's edits (`cut`, `delete`, `insertSilence`, `paste` and `draw`) can't be saved as
favorites: theirs name media files of the project, so `clip.saveFavorite` refuses them and the window says why.

## Process curve presets

The Presets menus of the Fade In, Fade Out and Envelope panels (reference manual pp. 589-590) keep the user's curves in
the settings folder, like the fade dialog's presets ([fades.md](fades.md#presets)): file `offline-process-presets.json`,
so they come back when Kuhbeat starts again. `clip.processPresets` lists them, each with `name`, `factory` (false: they
are all the user's), `type` (`fade` for Fade In and Fade Out, `envelope` for Envelope) and `settings`;
`clip.saveProcessPreset` adds or replaces one with `name`, `type` and `settings`, replacing only a preset of that type
and name; `clip.removeProcessPreset` removes the one with `name` and `type`, so a fade and an envelope preset may share
a name. They emit `clip.processPresetsChanged` with their names. A fade preset's settings are a fade curve (`shape`, and
`points` and `interpolation` when drawn with points); an envelope preset's are `points` with positions from 0 to 1
across the section, volumes in dB and curve bends, and `interpolation`. Applying a preset fits it to the section shown.
## In the UI

Audio > Processes (#2867) applies the processes above except `envelope`, Audio > Remove Processing takes every process
of the selected clips away, and Audio > Offline Processing (F7) opens a window that lists the processes of the selected
audio. `src/app/appaudioprocesses.cpp` finds what they work on:

| Where the command runs | What it processes |
|---|---|
| The project window | The selected audio events, each on the section of its clip that it plays, or the parts of the events on the selection range's tracks that it touches |
| The audio part editor, while it has the focus | Its selected events, the same way, or the same range's parts of the events on its lanes |
| The pool, while it has the focus | The selected clips as a whole |
| The sample editor, Process section > Processes | The selection range, or without one the event's section |

An event's offset and length are frames of its source, warped or not, so a warped event processes the source frames it
plays. A selection range in the project window or the audio part editor is mapped through each clip's warp to the source
frames of each event it touches, on the range's tracks or lanes; events it doesn't touch are left alone. Sections of a
clip that overlap, as those of shared copies do, are processed once, as one section.

When something outside the selection uses a selected event's clip too (another event, a sampler track or a drum pad, by
`pool.get`'s `used`), the dialog asks before it processes anything (#2870, pp. 387-388, 575): New Version gives each
selected event of such a clip a version of its own (`sharedCopies` `newVersion`), Continue processes the clip for all
its users, Cancel changes nothing. While it asks, the dialog names the first such clip and hides the settings. One
answer counts for all selected events, and Remove Processing asks the same way. Clips selected in the pool are processed
for all their users without a question. The preference On Processing Shared Clips (`editing.onProcessingSharedClips`,
reference manual pp. 1597-1598) answers the question in advance: openOptionsDialog asks, as above, createNewVersion
gives the selected events new versions and processExistingClip processes the existing clips for all their users.

| UI command | What it does |
|---|---|
| `audio.processFadeIn`, `audio.processFadeOut` | Asks for the curve shape |
| `audio.processGain` | Asks for the gain |
| `audio.processInvertPhase` | Asks for the channels; applies at once when every clip is mono (p. 591) |
| `audio.processNormalize` | Asks for the peak level or the loudness |
| `audio.processPitchShift` | Asks for semitones, cents, Time Correction, the preset, Keep Formants, the formant shift, and the spectral presets' window and smear |
| `audio.processResample` | Asks for the New Sample Rate or the Difference; each shows the other |
| `audio.processTimeStretch` | Asks for the Time Stretch Ratio, or for the resulting length in samples or seconds or the resulting tempo, which make one, and for the preset |
| `audio.processStereoFlip` | Asks for the mode; enabled when every clip is stereo |
| `audio.processRemoveDcOffset`, `audio.processReverse`, `audio.processSilence` | Applies at once |
| `audio.removeProcessing` | `clip.removeProcess` with `all` for each processed clip |
| `audio.makeProcessingPermanent` | `clip.makeProcessingPermanent` for each processed clip, as one undo step |

They are disabled without a selection they apply to, the last two also without a processed clip in it. All but the last
open one modal dialog, `resources/ui/audio-process.rml`, whose settings start with those last used for the process (p.
576), in the window below too. The settings' controls are in `resources/ui/audio-process-forms.lua`, for both. It runs
one job after the other, because a job fails when the project changes while it runs, and closes when all are done. All
sections are one undo step, joined with `history.join`; a step from something else between them begins a new group, so
that edit stays in its own undo step. The dialog shows the clip's name, "(1 of 2)" with several sections, and the job's
progress. Cancel, or closing the dialog, cancels the running job; the sections done before stay processed. When a job
fails or the engine refuses one, for example for a locked event or a frozen track, the dialog shows why and stops there;
OK goes on with that section.

Make Processing Permanent asks nothing first: the reference warns there because it can't undo it, GNUbase can.

```
#audio-process                  audio-process.rml, attributes process, events or clips, and start and end or sections
  #audio-process-title          the process
  #audio-process-clip           the clip processed, and "(1 of 2)" with several sections
  #audio-process-fields         a .field per setting: #audio-process-curve (a fade's display, -shape, -interpolation
                                and presets), -gain, -channels, -mode, -peak, -loudness,
                                -semitones, -cents, -preset, -formants,
                                -formantShift, -window, -smear
  #audio-process-question       New Version or Continue, shown while the dialog has the class asking
  #audio-process-message        the progress, or why it failed
  #audio-process-cancel, #audio-process-ok
  #audio-process-new-version, #audio-process-continue   in the place of OK while it asks
```

### The offline processing window

`window.offlineProcessing` (F7, pp. 576-588) opens or closes it, a window of its own that workspaces keep
(`resources/ui/offline-processing.rml`). It shows the audio that was selected last, in the project window, the audio
part editor, the pool or the sample editor (its range): the app compares each window's selection in every step and hands
the one that changed to the document.

- **The process list** has the clip's processes in their order, with a Bypass button and a mark on those that work on a
  part of the selected audio only. Dragging one onto another puts it in that one's place. With several clips it lists
  the types by name, with how many there are of each, and changes all of them together (p. 581).
- **The process panel** shows the settings of the process selected in the list. With **Auto Apply** (on at first, kept
  while GNUbase runs) a process added and every changed setting is rendered at once; a value that changes again while it
  renders starts over with the new one. Without it, Apply or Discard end what was changed. Processes without settings
  are always applied at once. Reset takes the default values, Delete removes the selected processes. The panel keeps
  the form while a change of it waits or renders, so an open list and the field being edited stay until the settings
  they show arrive. Time Stretch shows the length and tempo of the audio it gets from the processes before it.
- **Curve editors** (reference manual pp. 589-590): Fade In and Fade Out show a fade display, a Curve Shape list and a
Curve Type list (Spline, Damped Spline, Linear), and Envelope an envelope display with a curve point per point of its
volume envelope and the same Curve Types, its volumes on the event volume line's scale (0 dB in the middle). A click on
a display adds a point, a drag moves it and a drag outside removes it; the window applies the curve when the drag ends,
if it changed, so a click on a point without moving changes nothing; changing the fade's shape drops its points. An
envelope's points lie between its section's start and end, kept from 0 to 1 in the panel and placed in each section's
frames when several clips or events are selected. Without `interpolation` an envelope plays and shows as Linear; only a
new one starts as Spline. The Presets menu (Preset, a name typed into the field, Save Preset and Remove Preset) saves
the curve shown and applies a saved one; changing a curve clears the chosen preset.
- **Audition** (`#offline-audition`, `#offline-audition-loop`, `#offline-audition-volume`, reference manual pp. 578-579)
  plays the selected audio as it plays now, from the start of the selected section to its end, with `audition.start`,
  and stops it with `audition.stop`, or when the selection changes or the window closes. Audition Loop repeats the
  section until Audition is clicked again, and Audition Volume sets the level, also while it plays
  (`audition.setLevel`). The button is on only while `audition.changed` says that an audition of the window's clip
  plays.
- **The context menu** cuts, copies and pastes processes with their settings, also to other audio, saves them as a
  favorite, deletes them, one or all, and makes the processing permanent. An envelope's points keep their distance from
  the start of the section; those behind the clip's end go to it.
- **Favorites** below the list keep single processes or batches on 4 banks (`#offline-bank`): dragging one or more
  selected processes there saves them, asking for a batch's name when there are several; click a favorite to apply its
  processes at once, also without Auto Apply, without the plug-ins that aren't installed. Its context menu renames or
  deletes it (pp. 583-585). The user setting `editing.offlineProcessingFavorites` keeps them globally.
- **Keys** (pp. 577, 597-598): Enter applies and Delete discards settings not applied yet, in the list and in the panel.
  In the list also Up and Down, Mod+A, Mod+X, Mod+C, Mod+V, and Delete, which removes the selected processes when no
  settings wait.
- **Shared copies.** The first change asks for New Version, Continue or Cancel in the panel, as the dialog does; On
  Processing Shared Clips answers in advance. The answer counts until other audio is selected. The sample editor
  answers its shared-copy question the same way (reference manual pp. 1597-1598).
- Changes run one after the other, each clip or section as a job; the steps of one change are joined into one undo
  step, and a step from something else begins a new group after it. When one fails, its reason shows at the bottom and
  the changes waiting behind it are dropped. Audio selected while they run shows once they are done.

```
#offline-add, #offline-auto-apply (.checked), #offline-audition, #offline-audition-loop (.checked),
#offline-audition-volume, #offline-audio   the toolbar; the names of the selected clips
#offline-add-menu               a menu item per process: #offline-add-envelope, -fadeIn, -fadeOut, -gain, -reverse,
                                -stereoFlip, -timeStretch, ...
#offline-list                   a listitem per process: .bypass (.checked), .name, .range, .count
#offline-panel                  #offline-title, #offline-fields with #offline-setting-<id> as in the dialog, and
                                #offline-apply, -discard, -reset, -delete
  #offline-question             #offline-new-version, -continue, -cancel, shown while the document has the class asking
#offline-favorites              #offline-bank (0-3), #offline-favorites-list with a listitem per favorite (.name), and
                                #offline-favorite-prompt: #offline-favorite-prompt-title, -name, -error, -ok, -cancel
#offline-message                the progress, or why a change failed
#offline-list-menu              #offline-menu-cut, -copy, -paste, -favorite, -delete, -delete-all, -permanent
#offline-favorite-menu          #offline-favorite-rename, #offline-favorite-delete
```

## Other edits and files

- `track.splitToMono` gives the mono clips no processes and no source: their files are split from the processed audio.
- A minimized backup cuts neither a processed clip's rendered file nor a clip's source file, since processing renders
  from the whole source.
- `media.conform` and `media.relinkResampled` move each process's section and envelope points to the source file's new
  sample frames, scaling them and their offsets into inserted silence without rounding so that a position between two
  frames stays there, and clamp sections to its new length. Relinking a processed clip's source file to one of another
  length or sample rate is refused, since the next render would change the clip's length. The source and the rendered
  file are converted each by itself, so with a process that changes the length they can be some frames apart
  (`OfflineFrames::fits`), more so the longer it stretches; the next render makes up for it, and the events follow. A
  paste process's media file is conformed and relinked like any other media file of the project.
- `media.removeMissing` removes a processed clip with its events when its rendered file, its source file or a paste
  process's media file is missing.
- A project file loads without the processes this version doesn't know, whose section isn't within the source file, or
  whose settings don't fit the source's channels or length, with a warning for each; processes without an id get one
  after the highest id. When the processes left don't make the clip's length from the source's, all of them are left out
  and the clip plays its rendered file as it is.

## Not yet

- Pitch Shift's multi-shift and envelope modes (reference manual pp. 592-594).
- FX chain presets and insert effects as offline processes (reference manual pp. 582-585).
- The UI for adding a plug-in effect and choosing or editing it, and the Tail and Extend Process Range toolbar controls:
  the engine takes them as the `plugin` process's `tail` setting and `clip.addProcess`'s `extend`.
- Auditioning only the processes from the top of the process list up to the selected one: Audition plays the clip as it
  plays now, with all its processes (reference manual p. 579).
- Alt/Opt-clicking Audition to leave the selected process out (reference manual p. 579).
- The waveform behind the fade and envelope displays (reference manual pp. 589-590).
- Time Stretch's Define Bars and Range sections with Use Locators (reference manual pp. 596-597).

## Tests

`tests/audioprocesses_ui_tests.cpp` drives the UI: Reverse and Normalize from the Audio menu on the part of the clip
that the event plays, with undo; the type, settings and section that each command sends; the last used settings;
overlapping sections processed once and several clips one after the other; progress and Cancel with a held job; the
refusal for a locked event and a frozen track; New Version, Continue and Cancel for a shared clip, also for several
events, a drum pad as the other user and Remove Processing; disabled items; Remove Processing and Make Processing
Permanent with undo; the sample editor's range, and its edits added as processes; a warped event and a selection range
over a stretched one; the pool's clips and the audio part editor's events; a selection range over several events in the
project window; the On Processing Shared Clips choices; and one undo step for several clips, also with an edit from
something else between them. `tests/audioparteditor_ui_tests.cpp` checks a selection range over several events in the
audio part editor. `tests/offlineprocessing_ui_tests.cpp` drives the offline processing window: adding, changing,
bypassing, resetting and removing processes with and without Auto Apply, dragging, copying to other audio, an envelope
among them, its keys, several clips at once and one undo step for them, the question about shared copies and the
preference, a setting changed while it renders, the linked fields of Time Stretch and Resample, also on several sections
of a clip and with two stretches, and favorites and batches with banks, unavailable plug-ins, renaming and deleting
them, and the refusal of a sample editor edit. It also drives the fade curve editor with points, Curve Type and presets,
the Envelope process's curve display and its points, Curve Type, Reset and presets, an envelope added and changed on
several events of different lengths and places, one without an interpolation staying linear, a point inside inserted
silence keeping its place, a Curve Type list staying open while the point's change is applied, one undo step for a drag
in a display whose click on a point changes nothing, and Audition with loop, volume, stop, another clip's audition and
closing the window. `tests/localizeddialogs_ui_tests.cpp` audits the text of the dialog and the window.

`tests/offlineprocessing_tests.cpp` checks the engine: every built-in process; the ones that change the length with
events, fades, volume curves, regions, hitpoints, warp and the definition grid following and going back, sections that
stay on their audio, saving, conforming and new versions; the refusals, job cancellation and a stale revision, making
processing permanent with undo, saving and loading the stack with `pool.removeUnused` keeping the source, processes left
out of a project file with warnings and new ids, sections and envelope points moving with `media.conform` and
`media.relinkResampled`, relinking a source to another length refused, and `media.removeMissing` removing a processed
clip whose source is missing. It also checks that saved projects and backups leave out the replaced renderings, and the
source after the processing was made permanent, also in a loaded project (#2831), and processing one event of a shared
clip: a new version or all copies with undo and redo, sampler tracks and drum pads as users, and locks (#2870). It also
checks sample editor Cut, Delete, Insert Silence, Paste and Draw as processes: after other processes, bypassed, removed
and restored bit for bit, saved and loaded, with the paste media kept in the pool and refused by `media.remove`; edits
inside and across inserted silence, a section that an earlier process took away, processes next to inserted silence when
it is bypassed, removed or moved behind, Insert Silence in a warped clip keeping its tempo and timing outside the
silence when bypassed or moved, also on a beat, envelope points inside inserted silence rendered, saved and conformed,
deleting a whole clip or a section with events, and conforming sections between source frames without rounding. It also
checks plug-in effects as processes, through a built-in effect and one in a host process: parameters on top of a saved
state, saving and loading, latency compensation, a tail mixed with the audio behind its section and growing the clip
only past its end while the warp and grid in front of the old end stay, also after a Time Stretch, bypassing a process
whose plug-in isn't installed, the event's part of the clip by default and `extend`, and the refusals, including missing
or instrument plug-ins, bad settings, a tail on a built-in process, `extend` without an event or with a start, and a
tail with `extend`. It also checks the favorites commands: saving single processes and batches on banks, listing,
renaming and removing them, refusing a 37th, an empty name, a bad bank or process type, the sample editor's edits,
saving a plug-in that isn't installed, and the On Processing Shared Clips preference. It checks the fade process's
curves drawn with points and their interpolation, the Envelope process's `spline` and `dampedSpline` curve types, and
the offline process curve presets of both kinds, told apart by type and name, kept in the settings folder and coming
back when Kuhbeat starts again.

