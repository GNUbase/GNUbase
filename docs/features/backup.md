# Self-contained projects and backups

A project that is moved or archived needs its media with it (#170). `src/engine/media/backup.h` has the file work; the commands are in the project model.

- The **project folder** is the folder of the file the project was last saved as or loaded from (`project.location`; `project.save` announces it with `project.saved`); its **media folder** is `Audio` in it. A project without a file has the folder that `project.new` made it in (`folder`), or neither. Auto saves go into the `Auto Saves` folder in the folder of the project's file; those of a project without a file go into the settings folder's, also if it was made in a project folder ([project-files.md](project-files.md)).
- `media.add` with `copy` adds a file from outside the project folder where it is and copies it into the media folder as a job, which then points the media file at the copy (the engine part of the import option, #92). Names stay unique: `take.wav`, `take-2.wav`.
- `media.prepareArchive` copies external media into `Audio`, freeze files into `Freeze`, and track pictures into `Track
  Pictures` (the reference manual, p. 125), each path once per kind even when tracks share it. The job points media and
  tracks at the copies as one undo step (`media.relink`, `track.relinkFreeze`, `track.relinkPicture`); unreadable files
  are listed as `missing` and keep their paths. Picture entries in `copied` and `missing` have `tracks` and `picture:
  true`. Tracks whose freeze or picture paths changed meanwhile are listed once in `changedTracks`, keep their edited
  paths, and unused copies are removed. With `media`, only the given media files are copied, without freezes or
  pictures. Save again without embedding to keep the relative paths, so the folder can move.
- The first save of a project that had no file copies the files it recorded, converted on import, rendered, flattened
  and froze meanwhile, which went into a folder outside any project (`unsavedMediaFolder`: `Recordings` in the settings
  folder, or the temporary folder), into its media and `Freeze` folders in the same way (#611): `project.save` returns
  that copy's job as `job` (null without one) and points the project at the copies as an undo step of its own. One
  save's copies run at a time: a save while they run starts none, and the next save copies what is left. Saved without
  its media, the project file refers to the copies once the job is done ([project-files.md](project-files.md)). When the
  project is closed without saving, those files stay in the folder. A project made in a project folder has its files
  there already, and copies them only when its first save goes elsewhere, also into a folder inside that one. Later
  saves elsewhere refer to them where they are.
- A save without the media, also Save New Version, copies the samples of loaded track presets (`Track Presets/<name>
  media` in the settings folder) into the media folder in the same way: they move with the project folder then, and
  `media.cleanup` in another project, which can't know that this one uses them, doesn't take them from it.
- The copy jobs (`startMediaCopy`: the first save's, `media.prepareArchive`'s, `media.add`'s and the import's) copy into
  the media folder that the project has when the copies are done: if it was saved under another name in another folder
  meanwhile, they remove their copies and copy the files again into that folder's `Audio`, `Freeze` and `Track Pictures`
  folders, leaving out those inside it, so that the project isn't pointed at copies in the earlier project's folder
  (#2001). So a save while the first save's copies run needs none of its own.
- Freezing, render in place, flattening and the sample editor's processing of a project without a file write into the same folder outside any project; without a settings and a temporary folder there is none, and they are refused, as the recorder and the import are (#2001).
- `media.relink` points media files at other files with the same sample rate and channel count, as one undo step, and
  gives each the length of its new file (#506). Clip fades, warp data, hitpoints, regions and audio events, in every
  track version, that extend past a shorter file's end are trimmed to it or removed if they no longer fit, in the same
  step. The copy jobs give it `project`, the project open when they started, so that one opened meanwhile is left alone:
  its entries are skipped, the copies removed and the media reported as `changed` ([pool.md](pool.md)). An entry with
  `length` is skipped, not refused, if its file went or doesn't fit, as `media.locate`'s job needs.
- `project.backup` writes a copy of the project as it is into an empty or new folder: `<name>.dawproject`, its media in
  `Audio` and its frozen tracks' freeze files in `Freeze` and track pictures in `Track Pictures` (each path once per
  kind, also when tracks share it; [render-in-place.md](render-in-place.md)), referred to relatively, so the backup
  opens on another machine. The open project and its files stay as they are. It runs as a job (see
  [architecture.md](../architecture.md#engine-api)): it copies in 1 MB chunks, reports progress, and if it is cancelled
  or fails it removes what it wrote. The files it reads are opened as the readers open files, so a file can be replaced
  or deleted while the backup reads it, on Windows too, and the copy reads the old file to its end (#963). Options:
  - `minimize` writes only the ranges of each audio file that its audio events play, plus `handles` seconds on each side, merged where they overlap and joined one after the other; the events' offsets move with them. Ranges of a file at another sample rate than the project's start on the resampling grid, which counts from the file's first frame (a multiple of 147 frames for 44.1 kHz in a 48 kHz project), so every file plays sample for sample the same. A minimized file keeps its format where GNUbase writes it without changing a sample (16- and 24-bit WAV, AIFF and FLAC, float WAV) and is a 32-bit float WAV otherwise, which holds every sample as it is read. 32-bit integer and 64-bit float files, whose samples don't fit into a 32-bit float, and Broadcast Wave files, whose time reference counts from the first frame, are copied whole, as is a file that no range leaves out. Other metadata, such as tags or cue points, isn't kept in minimized files.
  - `removeUnused` leaves out clips that no audio event uses and media that no clip uses.
  - `name` names the file and the backed-up project; without it, the backup gets the name that `project.location` tells as `name`. It must be a name that files can have on every platform: no `<>:"/\|?*` or control characters, no dot or space at the end, which Windows drops, and not a name that Windows keeps for a device (`CON`, `PRN`, `AUX`, `NUL`, `COM0` to `COM9`, `LPT0` to `LPT9`, also with a superscript 1 to 3), or such a name with an extension (`nul.mix`), which is a device there before Windows 11. Without `name` the backup is named after the project file: its whole name without the dots and spaces at its end and the `.dawproject` extension before them, as for versions and auto saves ([project-files.md](project-files.md)), or else after the project. Either name then has the characters files can't have replaced by `_`, the dots and spaces at its end dropped and `_` before a device's name: a project `CON`, or a file `CON.dawproject` on Linux, backs up as `_CON.dawproject`.
  - `activate` opens the backup once it's done, unless the project changed meanwhile or a hosted plugin didn't tell its
    state in time (`outdatedPlugins`, [plugin-slots.md](plugin-slots.md#what-a-plugin-changes-by-itself-2937)). A
    recording that runs, or whose takes are still on their way, is another reason to keep the project: it and its takes
    don't advance the project's revision, so the backup would replace the project and drop the running take. The backup
    then stays unopened, and the result says whether it was opened, and why not (#3323).
  - The files in the project folder's `Mixdown` folder, where File > Export > Audio Mixdown suggests to put mixdowns ([mixdown.md](mixdown.md)), go along into the backup's `Mixdown` folder, with the folders in it, empty ones too, unless `skipMixdown` is true (the reference manual, p. 137). A backup into a folder inside `Mixdown` leaves itself out. Links to folders in there aren't followed, so one to a folder above it doesn't copy that folder again and again. Files and folders get free names as media do: two files whose names differ only in case, from a file system that tells them apart, become `Mix.wav` and `mix-2.wav`, so that neither overwrites the other on a backup drive that doesn't, and a file `Notes` and a folder `notes` become `Notes` and `notes-2`, which can both be there.
  - `currentVersionsOnly` (offline processing #141, track versions #165) and `skipVideo` (#198) are accepted and do nothing until those exist.
  - A media file, freeze file or track picture that can't be read doesn't stop the backup: the result lists it under
    `missing` (`{media, path}`, `{track, path}` for each track that plays a freeze file, or `{track, path, picture:
    true}` for each track that uses a picture), and the backup keeps its old path. Nor does a file in the `Mixdown`
    folder that can't be read, such as one that another program locks or that went meanwhile, or a folder in there that
    can't be listed: they are listed as `{path}`, a folder as `{path, folder: true}`, and left out, the folder with what
    it holds (and without the folders in it that it couldn't list either).

- `project.location`'s `name` is the name a backup gets without `name`: after the project file, or else the project, made a name that files can have, as above.

## In the UI

- **File > Back up Project...** (`file.backup`, `ui::ProjectFiles`) asks for the folder in the OS's folder dialog, then shows the Back up Project Options dialog (`resources/ui/backup-project.rml`, the reference manual pp. 136-137): Project Name, which starts as the engine's default name (`project.location`'s `name`, also for a project without a file) and goes to the engine as `name` only when it was changed, so the engine's own default name stays as it is otherwise; Keep Current Project Active, checked by default, which is `activate` unchecked; Minimize Audio Files (`minimize`), Make Offline Processing Permanent (`currentVersionsOnly`), Remove Unused Files (`removeUnused`), Do Not Back up Video (`skipVideo`) and Do Not Back up Mixdown Folder (`skipMixdown`). Make Offline Processing Permanent and Do Not Back up Video are disabled until they have an effect (#141, #165, #198). OK sends `project.backup`.
- While the backup's job runs, `resources/ui/backup-progress.rml` shows its progress and the file it copies (`job.progress`), and once a `job.progress` has come its progress no longer goes back to the older answer of its `job.get` check (#2172); its Cancel, or closing it otherwise, also with its window, such as a panel's own window that the user closes, cancels the job, which then removes what it wrote (#1206). Once the job ended the dialog closes. It doesn't take its turn with the other project dialogs, which open over it meanwhile, such as an error or another backup's options, and quitting doesn't close it before it asks about unsaved changes: the backup runs on unless GNUbase quits, which cancels it. Each window shows one backup's progress at a time: a backup asked for in another window meanwhile, such as a panel's own window, shows its progress there (#1109), and one asked for in a window that shows another's progress runs without. One whose window went before `project.backup` returned, such as a panel's own window closed right after OK, shows its progress, or its refusal, in the main window (#1372). What a backup has to say once it ended shows in its window, or in the main window if that window went meanwhile (#1206). A backup that is refused, or whose job fails, shows its error, as does one that couldn't read files or Mixdown folders (`missing`, counted by path, as files and folders, and shown by name) or was to be opened but wasn't (the job result's `activationError`).
- The UI keeps the job ids that its own `project.backup`s returned and reports only those jobs, in the window that asked: a backup that an MCP client or a Lua script starts shows nothing there (#944).
- **Media > Prepare Archive** (`pool.prepareArchive`, `ui::PoolPanel::prepareArchive`) first asks, as the reference does (p. 135), when the project has files outside its folder that it can copy (`pool.get`'s `externalFiles` without its `missingExternalFiles`): `resources/ui/prepare-archive.rml` says how many, and how many more are missing, before it asks whether to copy them, and sends `media.prepareArchive` with Proceed. Without such files, or for a project without a file, which the engine refuses, it sends it at once. Its result shows in the pool's message line, as the other Media menu commands' do ([pool.md](pool.md)): its progress, then e.g. "Copied 2 files into the project folder; 1 missing file wasn't copied; 1 file changed meanwhile and was left as it is.", or why it failed, such as a project that was never saved.

## Tests

`tests/backup_tests.cpp` tests the commands, `tests/projectfiles_tests.cpp` the dialogs. What must happen while a backup or copy job runs, such as `job.cancel`, an edit that keeps `activate` from opening the backup, a relink by hand, or another backup into the folder the job writes into, happens while `test::HeldJob` (`tests/testutils/heldjob.h`) holds the job at its first `job.progress`, mostly through `test::whileHeld`, so that the job can't get further or end first, however the threads are scheduled (#1154). It can hold the first jobs of a kind too, each at its first `job.progress`, as for two backups whose progress shows in two windows at once; `a HeldJob holds the first jobs of a kind, each once, and lets the later ones run` tests that. Only the job's thread waits: events and commands go on meanwhile, as `a job held at its first progress keeps no command or event waiting` shows; another test has a hold lapse and the job run free, held at its first `job.progress` only, and `whileHeld fails a test whose hold lapsed`, tagged `[!shouldfail]`, shows that `whileHeld` fails a test whose hold lapsed while it did what must come first, also while the job still runs: there the test keeps the job at its next `job.progress` with a hook of its own, so that only the lapse check fails (#1430). `a file being backed up can be replaced and deleted meanwhile, on Windows too` doesn't hold a job at its first progress: `Engine::setJobProgressHook` runs on the job's thread after each chunk's progress, and there the test replaces or deletes the file being read, so the copy really has it open (#963).

`tests/backup_tests.cpp` also moves a backup and a prepared archive after deleting the original pictures, checks shared
pictures and colliding filenames, keeps pictures already inside the project folder, reports missing and unreadable
pictures, and undoes and redoes the archive's media and picture paths together. `tests/pool_tests.cpp` holds picture-
copy jobs while pictures change, tracks are removed, another project opens, the project is saved elsewhere or the job is
cancelled; it checks that edits survive and unused copies go. It also checks `track.relinkPicture` guards, refusals and
undo/redo.

`a backup that opens itself during a recording leaves the project and the take as they are` records a take, has a backup
with `activate` end while the recording runs, and finds the project open and empty with the take in it afterwards
(#3323).

## Not yet

Video files, which Prepare Archive copies into the project folder itself, come with video (#198).
