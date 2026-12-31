# Pool

The pool lists every clip and media file of the project and manages them (#93, reference manual pp. 739-760): folders
that organize clips, which clips are used, missing files and where they went, removing unused media, importing into the
pool, inserting clips into the project (#2721), auditioning clips and conforming files to the project's sample rate. The
engine commands are in `src/engine/document/pool.cpp`, and what the pool does to files on the disk, renaming them with
their clips and emptying the Trash, in `poolfiles.cpp`; the panel is `ui::PoolPanel` (`src/ui/poolpanel.h`).

## Engine

- **`pool.get`** (query) returns the pool folders and every clip with its folder, how many audio events use it (`used`),
  its media file's path, sample rate, channel count and length, `missing` (the file isn't there) and `external` (outside
  the project folder; every file of a project that has none yet), `trash` (see Trash below), `rootKey`,
  `rootKeysDiffer` and `audioEvents` (see
  the Key column below), `snapPoint` (its clip snap point in clip frames, or null, see Clip snap point below), plus the
  info line's totals: `audioFiles`, `usedFiles` (media files an event plays), `missingFiles`, `externalFiles` and
  `totalSize` in bytes, plus `missingExternalFiles`, the external files that are missing, which Prepare Archive can't
  copy, and `missingMedia`, the ids of the missing media files, also those no clip uses. It looks at each media file on
  disk once (a `std::filesystem::directory_entry` for whether it is there and its size), not once per clip and again per
  file, since the panel asks after every edit.
- **Folders.** `poolFolder.add` (name, default New Folder; parent), `poolFolder.set` (rename, or move into another
  folder but not into itself or a folder inside it) and `poolFolder.remove` (what was in it goes into its parent).
  Clips have a `folder` (0: the pool's Audio folder); `clip.set` renames a clip or moves it into a folder. Folders
  only organize the pool: files keep their places. They are objects with ids in the document
  (`Project::poolFolders`), so they are in undo and in the project file's GNUbase entry. A file with a folder inside
  one that isn't there loads with it at the top; of folders inside each other in a loop, the first one (by id) goes
  to the top and the others stay inside it, as do folders that are only inside the loop.
- **Renaming a clip renames its file** (#2892, p. 745). `clip.set` with a new `name` renames the clip's media file and
  its peak file, if the file is in the project folder and only this clip uses it: not one that another clip plays or
  renders its offline processing from, that another media file, a freeze file or a track picture is too, or that is
  outside the project folder, as every file of a project without a project folder is; one that `project.new` made in a
  folder has it before the first save ([project-files.md](project-files.md)). A processed clip's rendered file, which it
  plays, is renamed, and its source keeps its name. The new name is the clip's, made one that every platform can have
  (`safeFileName`: `Lead: Vox` is `Lead_ Vox.wav`), with a number if another file has it (`Kick-2.wav`), as recordings
  get theirs (`createFreeFile`); a change of letter case only is a rename of the same file. A missing file, one that the
  file system doesn't rename, such as one that another application keeps open, or any file while an export, a render or
  a backup reads the project's files refuses the name, and nothing changes. Files that GNUbase plays or draws are opened
  so that they can be renamed meanwhile, on Windows too.
  - The undo step has the renames (`HistoryStep::renamedFiles`): undo renames the file back and redo again. They never
    fail for a file: one that is missing or locked by then, or whose other name another file took, such as a new
    recording, keeps the name it has, and the undo steps that knew it under the other one take over that name. A command
    or transaction that fails after a rename takes it back.
  - The project file refers to files by their names, unless it embeds them. So a project that closes without its changes
    being saved, by Revert, opening another one or quitting, gives the files that the saved project knows their saved
    names back (`ProjectModel::restoreFileNames`), except those that the project opened next, such as an auto save, has
    under their new names. A file that took a saved name meanwhile, as a new recording can, gets a free one
    (`Vocals-2.wav`), and Revert deletes it there if it is to delete the new files; clips that swapped names swap them
    back. While an export, a render or a backup reads the project's files, a project with names to give back can't
    close, except for the backup that opens itself (`project.backup` with `activate`). Nor can it while a job writes
    audio files (`clip.process`, `sampleEditor.process`, `event.closeGaps`, imports, conversions and copies into the
    project folder), which removes its file by name if the project closes first and could so delete one that got that
    name back, nor while a recording runs, whose open files Windows doesn't rename
    (`ProjectModel::requireFileNamesRestorable`).
  - After a crash the files keep the new names, which the auto saves have. Find Missing Files finds them for the project
    file, but not one whose old name another file took since: nothing is missing then, and the project file plays that
    other file until `media.relink` points it at the renamed one. Other projects, versions and templates that refer to a
    renamed file miss it in the same way.
- **Trash** (#2890, pp. 740, 747-748). `pool.trash` moves clips into the pool's Trash folder (a clip's `trash`; it keeps
  its `folder`) as one undo step, with the parameters and refusals of `pool.remove`: `withEvents` removes the events that
  play them, and a clip that a sampler track or a drum pad plays is refused. `clip.set` with `trash` false takes one out
  again. The project file keeps which clips are in it. Remove Unused Media leaves them there.
  - `media.emptyTrash` removes those clips and the media files that no other clip uses from the pool, deletes the files
    with their peak files from the disk and clears the undo history, since undo can't bring files back; no transaction
    can have it. `dryRun` lists what it would do, and `clips` limits it to some of them, as the panel passes those its
    question showed. A file outside the project folder, or one that another media file, a freeze file or a track picture
    is too, only leaves the pool. A clip in the Trash that an event, also one of an inactive track version, a sampler
    track or a drum pad plays, as one inserted from there, stays (`kept`), and so does a clip whose file couldn't be
    deleted (`failed`), for another try. If nothing goes, the history stays. It is refused while an export, a render or
    a backup reads the project's files. The project file on the disk still refers to the files until it is saved.
- **The Key column** (#1555, #1644, p. 417, [transpose.md](transpose.md)). `clip.set` `rootKey` gives every audio
  event that plays the clip that root key, also those in inactive track versions; the file stays as it is. `pool.get`
  gives each clip `rootKey`, the root key its audio events share (`""` when they have none or differ),
  `rootKeysDiffer` (they differ) and `audioEvents`, how many audio events play it, those in inactive track versions
  too: a clip without any has nowhere to keep a key, so `clip.set` refuses its `rootKey` (#1719).
- **Clip snap point** (#2721, p. 627). `clip.set` `snapPoint` sets where in the clip (its sample frames, within it) it
  snaps when inserted into the project, the clip snap point that is the template for its events' snap points; null
  leaves it at its start. `pool.get` and `project.get` give it, the project file's GNUbase entry keeps it,
  `media.conform` and `media.relinkResampled` scale it with the file, and the sample editor's Process edits move it with
  the clip's audio. Inserting a clip gives its events that snap point and positions them so it lands on the insert
  position; the clip's snap point in the sample editor is not shown yet.
- **Inserting clips** (`pool.insert`, pp. 745-746, #2721). Inserts pool clips at `position` (project samples, default
  the project cursor) as audio events that play the existing clips, without copying media, as one undo step: each event
  covers its whole clip and takes its clip's snap point, starting so that the snap point lands on `position` (the sample
  rate ratio, and warp in musical mode, included). `track` names an audio track to put them on; `oneTrack` puts all of
  them on one track, the first on `track` if given and on a new audio track otherwise, the first clip's snap point
  landing on `position` and each next clip starting where the one before ends, as `audioFile.import` with `oneTrack`
  places files, while without it the first clip goes on `track` and every other on a new audio track of its own, each
  at `position`. New audio tracks go at the end of the project, named after their clips and with the clips' channels;
  `lane` puts events that go on `track` on that lane. Missing and unused clips insert like any other, and undo removes
  the events and the new tracks. With `replace`, an audio event, a single clip replaces the clip its event plays
  (reference manual p. 247): the event keeps its edits, position, volume and fades, and its offset and length are
  trimmed to a shorter clip. Returns the new tracks and the events added or replaced.
- **`pool.removeUnused`** removes the clips that no audio event uses, except those in the Trash, then the media files no
  clip uses, as one undo step. The files stay on disk.
- **`pool.remove`** (#2885, pp. 746-747) removes the given `clips`, the media files of theirs that no other clip uses
  and the given `folders` (what is in them goes into their parent), as one undo step. The files stay on disk. Clips that
  audio events play, those of inactive track versions too, are refused unless `withEvents` is true, which removes the
  events with them and the crossfades from those; clips that a locked event, or one in a locked part, a sampler track or
  a drum pad plays always are. One refused clip refuses the whole command, and the error names a clip that a sampler
  track or drum pad plays before one that events play, since `withEvents` doesn't help with it. It returns the ids of
  the `clips`, `media`, `folders` and `events` removed. (`clip.remove` and `media.remove` each remove one that nothing
  uses.)
- **`media.prepareArchive`** gathers external media, freeze files and track pictures into `Audio`, `Freeze` and `Track
  Pictures` in the project folder as one undo step ([backup.md](backup.md)). Shared pictures are copied once; unreadable
  pictures are reported in `missing` with `tracks`, `path` and `picture: true`. Tracks whose picture changed during
  copying keep the edit and are listed in `changedTracks`; unused copies are removed. Save again without embedding to
  keep the new relative paths.
- **`media.cleanup`** lists the files that loads extracted and nothing uses (#1827), as the reference's Cleanup did:
  those in the project's media folder (`<name> media` next to its project file, named as its versions are: `Song
  media` for `Song.dawproject` and `Song.dawproject.`, `Mix v2.1 media` for a file `Mix v2.1`, #798) and in the track presets'
  (`Track Presets/<name> media` in the settings folder) that neither the project, nor a step of its undo history, nor
  its project file, nor another one or an auto save in the project folder, nor a project template (`Project Templates` in
  the settings folder) has as a media or freeze file or a track picture.
  Such are the numbered files (`2-kick.wav`) that a load puts beside a file with other content
  ([project-files.md](project-files.md), [track-presets.md](track-presets.md)), and the files of media files removed
  from the pool once no undo step has them. A peak file goes with its audio file, and the peak
  worker's temporary files are left alone. With `files`, it removes those of them that are among these from the disk,
  which undo can't bring back; the result lists the files removed and those that couldn't be (`failed`), with `sizes`,
  the bytes of each, and `size`, their sum. A project or track preset that loads again extracts what it needs. The
  project files and the templates, which `project.saveTemplate` saves without embedding media, are read for the files
  they refer to without embedding them, and one that can't be read refuses the command, so nothing goes that it may
  need; a file that a project elsewhere refers to without embedding it, which `project.save` with `embedMedia` false and
  `track.export` with `copyMedia` false write, counts as unused. That goes only for this cleanup: the recordings and
  other new files that such a track archive refers to are kept when the project is closed or reverted with
  `deleteNewFiles`, as those of a template are (#3294, [project-files.md](project-files.md)). The
  project's own paths may be relative to the working folder, as `media.add` and loads take them.
- **`media.locate`** looks for missing media files in a folder and the folders inside it, by file name, matching ASCII
  letters (A to Z) in any case; other letters, such as Ä and ä, must match exactly, since folding them would need
  Unicode's case tables. It takes a file only if it has the media file's sample rate, channel count and length, so a
  same-named file of another take (a common kick.wav) isn't relinked with events pointing past its end. A length that
  another application's project.xml gave for a file missing at load is its `duration` times the sample rate, off by the
  duration's rounding, so a file within a millisecond's frames fits too (#506). Of the files that fit, it takes the one
  closest in length, and of those equally close the one with the same spelling, and the media file takes that file's
  length; what played past a shorter file's end is trimmed, as `media.relink` does. `media` limits it to some media
  files, each looked for once however often it is given. Since the folder can be large (a whole drive), it runs as a job
  (see below). A file found that goes or changes before the job relinks it is skipped and reported as `changed` (its
  `media.relink` entry has the `length` the file must have), so the other files found are still relinked. A single file
  is relinked with `media.relink` ([backup.md](backup.md)).
- **`media.removeMissing`** removes the missing media files with their clips and the audio events that play them
  (`audioEvent.remove`, so crossfades from them go too), as one undo step; a clip whose offline processing source file
  is missing is removed too ([offline-processing.md](offline-processing.md)).
- **`media.conform`** writes each media file at another sample rate than the project's into the media folder as a
  32-bit float WAV file at the project's rate (as `media.convert` does) and points the media file at it, the
  reference's Convert Files with New + Replace in Pool. Clip fades, warp markers and their reset origins, grid start,
  edited beats, hitpoints, their minimum separation and regions scale to the new file frames, as do the offsets,
  lengths, fades, crossfades, snap points and volume curves of the events that play it, and the sections and envelope
  points of the clip's offline processes ([offline-processing.md](offline-processing.md)). The events' slice origins
  and both original and quantized reset timings move too, in every track version, so Reset Quantize and Reset Slices
  restore the same audio section in the new frames. Shorter files trim these saved sections and crossfade lengths to
  the file bounds, clamp saved snap points to the last frame and fit saved fade outs into the restored event's
  `fadeRoom`. Empty quantize originals stay empty so resetting still removes those split pieces. Beat numbers and clip
  tempo stay unchanged. Event fades fit the new `fadeRoom`, including stretched events whose fades exceed their
  source length. Shorter relinks trim region ends and drop empty regions, hitpoints and anchors outside the file. A
  grid start beyond the new end moves to its last frame; negative grid starts rescale without being clamped to zero.
  Rounding collisions drop later hitpoints and anchors, keeping their positions strictly increasing. A crossfade's
  `length` is in the frames of the event it goes into and its `outLength` in those of the event it comes from, so
  each scales with its own file. Media files that a video event plays, and silent video files, are left out, since a
  WAV file would lose their picture. A media file given twice in `media` is conformed once; one given that is missing is
  refused. The originals stay on disk; it needs a saved project and is one undo step. Converting runs as a job (see
  below); `media.relinkResampled` then points the media files at the new files and scales what plays them. That command
  takes the new file's sample rate and length, refuses a file of another channel count or without sample frames and a
  media file given twice (before it looks at whether the entries apply, since a second one would rescale what the first
  did), and skips an entry whose media file was removed or no longer has `from`'s path or `fromSampleRate`'s rate,
  and every entry if the project is no longer at `projectSampleRate` or another project is open (`project`). It
  refuses a processed clip's source file when its new length or sample rate doesn't match the rendered file.
- **Import.** `audioFile.import` with `clipsOnly` adds the files to the pool without tracks or events, with copy,
  convert and split channels as for any import ([file-import.md](file-import.md)).
- **Jobs.** `media.locate` and `media.conform` would hold up every other command while they look through a large
  folder or convert long files, so they run as jobs (#498, `Jobs` in [architecture.md](../architecture.md)), as
  copying media does. The command checks its parameters (the folder is there; the project is saved), copies what the
  job needs (the missing media files' ids, paths, sample rates, channel counts and lengths; the files to convert)
  and returns the job at once. `media.locate`'s job walks the folder, stopping between entries when cancelled, with
  `job.progress` naming the folder it looks in (at most every 50 ms, measured in the folder's own entries), and
  keeps only the files named like a media file it looks for, so a whole drive doesn't fill the memory. Then it
  opens the candidates, with `job.progress` naming each media file, and relinks the ones found with one
  `media.relink` in a transaction ("Locate missing files"), whose `from` makes it skip media files relinked or
  removed meanwhile and whose `length` skips files that went or changed since. Its result is `relinked`, `missing`
  and `changed` (found, but changed meanwhile).
  `media.conform`'s job converts into files it creates exclusively in the media folder, with `job.progress` in
  sample frames read and the file's name, stopping between pieces when cancelled; on cancel or failure it removes
  the files it wrote, so the project and the folder's files stay as they were (the folder itself stays, since other
  jobs and recordings may write into it). Then `media.relinkResampled` runs on the command thread in a transaction
  ("Conform files"), one undo step that skips media files whose path or sample rate changed meanwhile, and all of
  them if the project's sample rate changed meanwhile, and their new files are removed. Its result is `media`
  (conformed) and `changed`. With `merge`, the transaction has that merge key, so it joins the last undo step if
  that one has the key and nothing was undone since: the project setup dialog sets a new sample rate in a
  transaction with a key of its own and then starts the job with it, so that the rate and the conformed files are
  one undo step unless something else was done in between ([project-setup.md](project-setup.md)). Being jobs,
  neither can be part of a `history.transaction`, which is one step on the command thread and can't wait for one;
  so no file is written for a transaction that then fails.
- **`media.convert`** converts a media file in a job, off the command thread: the command checks its parameters and
  returns the job at once, `job.progress` says how far the conversion is, and `job.cancel` stops it. Once done, the
  converted file is added as a media file in one undo step ("Convert media file"); a cancelled or failed conversion
  changes nothing and removes only a file the job created, so a file already at `path` stays. A second conversion to a
  path a running conversion writes is refused. Its job result is `media` (`tests/streaming_tests.cpp`).
- **The project a job started for.** The final command of `media.locate`'s and `media.conform`'s jobs, and of the
  media copy jobs (`startMediaCopy`, [backup.md](backup.md)), gives `project`: `ProjectModel::openedRevision` when
  the job started, as `recording.add` does. If another project was opened meanwhile, e.g. another version of the
  same song with the same media ids and paths, `media.relink` and `media.relinkResampled` skip every entry, so
  nothing in it changes; the job reports the media files as `changed` and removes the files it wrote or copied.
  Since every edit command counts for `project.revision` even when it changes nothing, the job first asks
  `project.revision` and sends its command only if its project is still open, so a project opened meanwhile isn't
  even marked modified; the guard in the command is for one opened between the two. None of this runs on an audio
  thread; the render snapshot follows the new paths as it does for `media.relink`.

## Pool panel

- **Audio analysis.** Audio > Statistics and Audio > Spectrum Analyzer use selected clips, including unused clips, when
  the pool has focus in the lower zone. The same commands target its clips in a floating pool window, independently of
  project selection. They create no events or undo steps; see [audio-functions.md](audio-functions.md).
- **Opening it.** Media > Open Pool Window and Ctrl+P (Cmd+P on macOS; the reference's key, p. 1567) run the UI command
  `window.pool`, which shows the panel Pool in the project window's lower zone; like every panel it can open in a
  window of its own ([docking.md](docking.md)), which the command then brings to the front with the focus.
- **What it shows.** A toolbar, the message line, the info line (Audio Files, Used, Total Size, External Files, Missing)
  and a tree (`<listview id="pool">`, [widgets.md](widgets.md)) with the Audio folder, its folders and their clips,
  folders first and each by name, ASCII letters in either case alike (alpha before Bass), and the Trash folder with its
  clips (rows `f0`, `f<id>`, `c<id>` and `t0`), in the columns Media, Used (empty when unused), Status (Missing or
  External), Key (a drop-down list of the root key of the clip's audio events, `select[field=rootKey]`, which sets it
  with `clip.set`; #1555, p. 417), Info (sample rate, channels, length) and Path. The toolbar's View/Attributes
  (`#pool-attributes`, a pop-up menu `#pool-attributes-menu` as in the reference, pp. 417, 741) shows and hides every
  column but Media with its items Used, Status, Root Key, Info and Path; as in the reference, the Key column shows only
  once Root Key turns it on. Every text of the panel is the string table's (#52): the toolbar's buttons, the message
  line's sentences, the columns' headers, a clip's status and info with counted nouns and sizes, and the Audio and Trash
  folders' names. Which columns show is the user setting `ui.poolColumns` (one boolean per column, those it leaves out
  at their defaults), so it stays when GNUbase starts again, and its changes from MCP or Lua show at once; a hidden
  column has the state class `.hide-key` (and so on) on `.pool`, which the shared style sheet hides. The Key list is
  empty when the events' root keys differ, where "-" clears them, and disabled for a clip that no audio event plays; it
  holds only the key it shows until it gets the focus, when it gets all 13, so that a pool of thousands of clips doesn't
  hold 13 options for each (#1644). Rows have the state classes `.folder` or `.clip`, and clips `.missing` and
  `.unused`. It follows `history.changed` and `project.saved`, so changes from MCP, Lua or undo show, but not a step
  that changed only channels' levels and sends, such as a fader drag's (#1881): other channel-only steps, such as a drum
  pad's Reset Pad, change which clips the sampler tracks and drum pads play, which the Used column counts
  (`LevelSteps`). It reads the pool only while it shows (`Docking::showing`, [docking.md](docking.md)): behind another
  tab or in a hidden zone it notes that the pool changed, and `AppUi`'s step reads it once the panel shows again.
- **Auditioning** (pp. 743, 753, #2764). The toolbar's Audition button (`#pool-audition`, `.checked` while an audition
  plays from `audition.changed`) plays the first selected audio clip from its start to its end with its fades
  (`audition.start` with `clip`, `position` 0 and `end` at the clip's length) and stops it with `audition.stop`;
  clicking it again while that clip plays stops it, and selecting another clip and clicking it plays that one. With the
  user setting `transport.playbackToggleLocalPreview` on (on by default, Preferences > Transport, p. 1616), Space over
  the pool with an audio clip selected toggles the same preview instead of `transport.toggle`; off, or with a folder or
  nothing selected, and in a name field, a drop-down list or on a focused button, Space does what it otherwise does.
  Only audio clips are auditioned: folder rows are ignored, and a refusal shows in the message line as "Audition failed:
  ..." with `.error`.
- **Messages.** `#pool-message` says what the last pool command did: what Remove Unused Media and Remove Missing Files
  removed, how many files Conform Files converted, how many files Prepare Archive copied and how many media files and
  tracks it left alone because they changed meanwhile (`changed`, `changedTracks`, #2001), what Clean Up Media Folders
  removed from the disk, or why one failed, with the state class `.error`, which the themes color as danger. The app
  hears the results of `pool.removeUnused`, `media.removeMissing`, `media.conform` and `media.prepareArchive`
  (Media > Prepare Archive, [backup.md](backup.md)) from the toolbar and the Media menu alike
  (`EngineBinding::onResult`, [ui-engine-binding.md](ui-engine-binding.md)) and opens the pool to show them, bringing
  its window to the front if it is in one of its own, so Conform Files on a project that was never saved says to save it
  first. For Conform Files and Prepare Archive the result is a job: the line follows its `job.progress` (e.g. "Conform
  Files: 42 %, slow.wav") and shows what it did from its `job.finished`, or that it failed or was cancelled. A job that
  ended before its command's result came is asked for with `job.get`. While a job runs, the line's row (`.pool-status`)
  has the state class `.running`, which shows Stop (`#pool-stop`, as the reference's file search dialog has, p. 751);
  Stop sends `job.cancel` for it. Stop is only hidden otherwise (`visibility`), so the row keeps its height and the list
  doesn't move when a job starts. A rename, a move or New Folder that fails says so there too.
- **Editing.** The names of folders and clips are fields: what is typed renames them (`poolFolder.set`, `clip.set`)
  with Enter or when the field loses the focus; a name typed away keeps the old one. Clips dragged onto a folder's
  row move into it (`clip.set`, several selected clips in one `history.transaction`), out of the Trash too; clips dragged
  onto the Trash folder's row go there (`pool.trash`), at once unless events play them, which asks as Delete does. A
  drag lasts only while the
  button stays down on what it went down on (its `:active` state): a clip let go outside the panel isn't moved by a
  later click on a folder's name or a drag from outside onto a folder. New Folder adds a folder in the selected
  folder or the selected clip's folder.
- **Deleting** (#2885, #2890, pp. 746-747). Delete, Backspace and Edit > Delete (`edit.delete`) remove the selected
  clips and folders while the pool has the focus, in the lower zone or a window of its own (the focus zone `pool`,
  [key-commands.md](key-commands.md)), and never the events selected in the project window, also when nothing is
  selected in the pool. `resources/ui/remove-clips.rml` asks where clips go: Trash (`pool.trash`) or Remove from Pool
  (`pool.remove`). If events play any of them it says how many there are, and those events go too, all in one undo step.
  Folders alone and unused clips that are in the Trash already go without a question. The Audio and the Trash folder
  can't be removed (p. 740). The message line says what was removed, or why the engine refused, e.g. for a clip that a
  sampler track plays ("Delete failed: ..." with `.error`). Another project (`project.reset`) closes the question and
  deselects everything (#2960).
- **Media > Remove Unused Media** (`pool.removeUnusedMedia`, p. 747) and the toolbar's button open the pool and ask the
  same for the clips that nothing uses.
- **Media > Empty Trash** (`pool.emptyTrash`, `ui::PoolPanel::emptyTrash`, #2890, p. 747) opens the pool and lists the
  files that would go in `resources/ui/empty-trash.rml` (`#empty-trash-files`), with how many there are and their size;
  Erase deletes them with `media.emptyTrash`, and the message line says so, and names those that couldn't be deleted
  with `.error`. With nothing to delete the message line says that the Trash is empty, or that the project uses its
  clips.
- **From clips to events and back** (#2888, p. 748). Media > Select in Project (`pool.selectInProject`) selects the
  events that play the pool's selected clips in the project window; for an event inside an audio part, the part. If
  none does, the selection stays and the message line says so. Audio > Find Selected in Pool
  (`audio.findSelectedInPool`) opens the pool, unfolds the folders that hold them and selects the clips of the selected
  audio events and of the events inside the selected audio parts, or, with the focus in an audio part editor, of its
  selected events (`ui::PoolPanel::reveal`). A double click on a clip's row outside its name field and Key list opens
  the sample editor with the first event on the timeline that plays the clip (`EventDisplay::eventsPlaying`); for a clip
  that no event plays the message line says that it has to be inserted first, since `sampleEditor.open` takes an event.
- **Toolbar and Media menu.** Import and Media > Import Medium... (`pool.import`) open the OS's file dialog, then the
  Import Options dialog with `clipsOnly`; Find Missing Files (`pool.findMissing`) opens the Resolve Missing Files
  dialog (below); from the toolbar, the dialogs belong to the window the pool shows in. Remove Missing Files, Conform
  Files and Create Folder send `media.removeMissing`, `media.conform` and `poolFolder.add`.
- **Inserting clips.** Media > Insert into Project inserts the pool's selected clips at the project cursor, on the first
  selected audio track (also inside a folded folder) or on a new audio track when no audio track is selected: its
  submenu offers On One Track (`pool.insertOneTrack`) and Each on Its Own Track (`pool.insertSeparateTracks`). The items
  are disabled without a selected clip; selected tracks that aren't audio tracks are passed over. Clip rows drag out of
  the panel into the project window (the app converts the release from a floating pool window to the project window's
  pixels; on native Wayland the window system carries the drag, [cross-window-drags.md](cross-window-drags.md)):
  dragging the selected clips onto an audio lane makes events there at the drop time, the first snapped by the project's
  snap setting and each next one after the one before, following the lane's track, its time base and take lane; below
  the tracks a new audio track is created for them; and dragging with Shift onto an audio event replaces that event's
  clip with the first dragged clip. A clip let go elsewhere, or on a lane that isn't audio, creates nothing. Every
  insert or drop is one undo step and the Used column follows the new events.
- **Media > Clean Up Media Folders** (`pool.cleanup`, `ui::PoolPanel::cleanup`, #1827) opens the pool and lists the
  files `media.cleanup` finds unused: none says so in the message line; else `resources/ui/cleanup.rml` asks, as
  removing files from the disk can't be undone, with how many there are, their size in all and each file with its size
  (`#cleanup-files`), and Remove sends `media.cleanup` with them. The message line then says how many it removed and
  their size, and names the files it couldn't remove (`failed`) with the state class `.error`.

## Resolve Missing Files

`resources/ui/missing-files.rml` (#2823, reference manual pp. 750-752) lists the media files that are missing
(`pool.get` `missingMedia`, with their names and the paths they had). The app opens it by itself after every
`project.reset` whose project misses files, so when a project is opened, also one given on the command line
(`AppUi::showMissingFiles`), and Media > Find Missing Files and the toolbar's button (`pool.findMissing`) open it at any
time. Close leaves the project open with the files missing. It follows `history.changed`, so undo brings a relinked file
back into the list, and it closes with its project.

- **Browse for File** asks for a file for the selected missing one and sends `media.relink`: one undo step, refused with
  the engine's reason if the file's sample rate or channel count differ.
- **Browse Folder** asks for a folder and starts `media.locate`. The dialog shows the job's progress and, once it is
  done, how many files it found. Stop and Close cancel the job, which then changes nothing.

The OS's dialogs are the app's: the dialog's Lua calls the UI function `gnubase.ui.chooseMissingPath{media, name}` (no
`media` for the folder), and hears the answer as the document's event `pathchosen`. MCP and Lua clients do the same with
`media.relink` and `media.locate`. `tests/missingfiles_ui_tests.cpp` drives the dialog.

## Not yet

The Video folder, regions, the Record folder and Set Pool Record Folder; the Search for File dialog, which the
reference opens from Resolve Missing Files with Search Options (`media.locate` does its work); the search section; the
Musical Mode, Tempo, Sign., Algorithm, Type, Date, Origin Time, Image and Reel Name columns, and with them their
View/Attributes items; setting a clip's snap point in the sample editor (`clip.set snapPoint` sets it through the API);
Minimize File, New Version, Reconstruct, pool files and libraries; converting to other bit depths, channels and file
formats (only the sample rate is conformed); a theme color for missing clips; the cross-hair cursor and the position
tooltip while a clip is dragged from the pool into the project (p. 746); insert positions other than the project cursor
(p. 745).

## Checks

`tests/pool_tests.cpp` checks renaming files with their clips: undo, redo and a reopened project, free and safe names, a
change of case, external and shared files, a missing, a locked and an unnameable file, a transaction that fails, an old
name that another file took before undo and redo, and closing without saving, also after a new recording took a saved
name, clips swapped names or an auto save has the new ones, and not while a job writes files or a recording runs; the
Trash: moving clips there and back, the project file, and `media.emptyTrash` with each kind of remaining use, files
outside the project folder and a file that can't be deleted; and that none of it happens while a job reads the files.
`tests/poolpanel_tests.cpp` checks Delete, dragging and Remove Unused Media with the Trash, the question of Empty Trash,
a refused rename, Select in Project, Find Selected in Pool, also from an audio part editor, and double clicks.

`tests/pool_tests.cpp` also checks `pool.insert` on a given track and on new tracks: one undo step, positions aligned by
clip snap points in samples and ticks, missing and unused clips, `replace` keeping an event's edits and trimming a
shorter clip, clips on one track following each other, a clip's snap point with another sample rate and in musical mode,
`clip.set` setting, clearing and refusing snap points, a clip's snap point surviving a saved project, `media.conform`
and `audioEvent.add` refusing a snap point outside the event. `tests/sampleeditor_tests.cpp` checks that the sample
editor's Process keeps the snap point, and `tests/poolpanel_tests.cpp` that Insert into Project takes the first
selected audio track.

`tests/pool_tests.cpp` checks `pool.remove`: clips, files, nested folders and events in one undo step, a file that
another clip uses kept, inactive track versions and crossfades, and refusals that change nothing.
`tests/poolpanel_tests.cpp` checks Delete, Backspace and Edit > Delete in the pool with an event selected in the
project, the question for a used clip, a clip a sampler track plays, a clip still selected after Remove Unused Media,
the focus on the pool's tab, and the pool in its own window.

`tests/pool_tests.cpp` conforms and shortens clips with warp markers, definition edits, hitpoints and regions,
preserving stretched event fades within `fadeRoom`, undo/redo and subsequent warp edits. Resampling to fewer frames also
checks coincident anchors and hitpoints, anchors rounded onto clip endpoints and regions rounded to nothing. Markers
created from hitpoints and then warp quantized keep their rescaled creation and quantize origins; Quantize Reset
restores the rescaled originals, and Reset Warp Markers removes the generated markers while preserving manual ones.

`tests/pool_tests.cpp` also quantizes and slices events before conforming, resampled relinking and shorter same-rate
relinking, in active and inactive track versions. Both resets restore the rescaled sections within the file, including
offsets beyond a shorter file's end, saved snap points and stretched fade outs. Saved crossfades scale each side with
its own file, even when only the origin still refers to a changed source; undo/redo restore both states, and empty
quantize originals still remove their split pieces on reset.

`tests/pool_tests.cpp` also checks picture-copy jobs during edits, track removal, cancellation, project replacement and
saving elsewhere, plus guarded `track.relinkPicture` and its undo/redo. See [backup.md](backup.md) for moving the
resulting project folders.

`tests/audiofunctions_ui_tests.cpp` opens Statistics and Spectrum Analyzer through the Audio menu in the pool's zone and
the same commands in its floating window. It analyzes a whole unused clip independently of the selected project event,
without changing the document. See [audio-functions.md](audio-functions.md).

`tests/pool_tests.cpp` checks the engine: `pool.get`'s use counts, missing and external files and totals; folders and
`clip.set` as undo steps, their checks, and kept through saving and loading; `poolFolderOutside` on its own, and a
project whose folders point nowhere, loop or sit inside a loop loading with each loop broken once; `pool.removeUnused`
and `media.removeMissing` as single undo steps, also with a crossfade from a missing file's event, which goes and comes
back with undo; `media.cleanup` listing a numbered file of the project's media folder and of a track preset's, keeping a
removed media file's file while an undo step and then the project file have it, and removing only the listed files of
those given, with their peak files; keeping the files of media added by a path relative to the working folder, a frozen
track's freeze file also while only an undo step has the track, and a track preset's file that a template refers to; and
refusing, with every file kept, while the project file can't be read; `media.conform` scaling events and fades to the
new sample frames, crossfades between files at different rates in the frames each end is counted in, snap points and
event fades, and a media file given twice conformed once; and `audioFile.import` with `clipsOnly`. The acceptance test
relinks missing files: a saved project's files are moved into another folder while it is closed, the loaded project
shows them missing, `media.locate` finds one in a subfolder under another letter case and skips one whose channel count
doesn't fit, the event plays the same section, the saved project keeps the new path, and undo brings back the old one.
Another test has `media.locate` skip a same-named file of another length but take one within a millisecond of a length
that another application's project.xml rounded, give the media file the found file's length, which undo takes back, trim
the event of a file a few frames shorter than the rounded length to the new end, where `audioEvent.set` still changes it
and undo gives back both lengths, prefer the closest length over the same spelling and the same spelling over another
case among equally close ones, match ASCII letters in any case but not Ö for ö, and look for a media file given twice
once. Both run as jobs, which the tests wait for: `transport.locate` is answered while `media.locate` on a folder of
2500 files runs, whose progress names the folder; `job.cancel` stops `media.locate` and `media.conform` with nothing
changed and no file left in the media folder; a missing file removed while `media.locate` looks for it, a media file
relinked by hand while `media.conform` converts it, and a new project sample rate set meanwhile keep the edit, and the
conformed file is removed; `media.locate` relinks a file it found although another one it found no longer fits by the
time of the relink (undo took its media file back to another sample rate while the job looked), which it reports as
`changed`; `media.relinkResampled` refuses unknown media files, files of another channel count, missing or empty files
and a media file given twice, and skips entries whose `from`, `fromSampleRate` or `projectSampleRate` or `project` no
longer fit, and a media file given twice even when an entry wouldn't apply; `media.conform` refuses a given media file
that is missing and can't be part of a transaction, and with a merge key joins the last step only if that one has the
key; `media.relink` skips entries with `length` whose file went, has another length or doesn't fit, relinking the
others, and every entry for another project; and a project opened while `media.locate`, `media.conform` or
`media.prepareArchive` runs (another version of the song, same media ids and paths) is left as it was and unmodified,
the job's files removed. Only WAV files count as files in the media folder, not the peak files the peak worker writes
next to conformed files whenever it gets to them. The commands that must run while a job works, `job.cancel` among them,
run while `test::HeldJob` (`tests/testutils/heldjob.h`) holds the job at its first `job.progress`, so that the job can't
get further first, however the threads are scheduled (#1154): `test::whileHeld` starts the job, runs them while it is
held, checks that the job still runs and that its hold didn't lapse, and waits for it to end. It holds only the job's
thread, through `Engine::setJobProgressHook`, which runs on the job's thread outside every lock: events and commands,
also those that send events, go on meanwhile. `tests/poolpanel_tests.cpp` drives the panel in the app's UI with
`ui::Automation` and audits its texts in pseudo mode: Media > Open Pool Window and its key, the rows and columns,
renaming by typing, dragging a clip onto a folder, New Folder and Remove Unused Media with its message, undo from
another client, the View/Attributes menu hiding and showing columns, the Key column only once Root Key turns it on, and
`ui.poolColumns` set from another client, Import Medium through the Import Options dialog; names sorted in any case, a
clip let go outside the panel not moved by a click on a folder's name or a drag from outside, a name typed away kept, no
reading while another tab shows; Conform Files from the Media menu on a project that was never saved opening the pool
with the error, and on a saved one showing the job's result once it is done, its progress, and Stop, which cancels it
without moving the list; a failed job's message; Media > Clean Up Media Folders saying that nothing is unused in an
unsaved project, its dialog's text, file list and sizes, Cancel keeping the file, Remove deleting it and saying so, and
a refused `media.cleanup` (a project file it can't read) named as failed with `.error`; and, with a panel and binding of
its own, a job that ended before its command's result came (the `job.get` path), and the files Clean Up Media Folders
couldn't remove (`failed`) named with `.error`. `tests/docking_tests.cpp` checks `Docking::showing`,
`tests/enginebinding_tests.cpp` `EngineBinding::onResult`.

`tests/poolpanel_tests.cpp` checks that `window.pool` and the results of `pool.removeUnused`, `media.removeMissing` and
`media.conform` bring the pool's window to the front when it is in one of its own. It also inserts selected clips
through Media > Insert into Project on one track, on separate tracks and without a selected track on a new track, with a
missing clip, snap-point alignment, one-step undo and the Used column following; and drags clips into an audio lane with
snap on, below the tracks to a new audio track, and with Shift onto an event to replace its clip. It also auditions
clips through the toolbar's Audition button and Space with `transport.playbackToggleLocalPreview` on and off, checks the
button from `audition.changed` including a clip that plays to its end, and shows an audition failure in the message
line.
