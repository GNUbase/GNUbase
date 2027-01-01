# Project handling

Creating, opening and saving projects (#77, reference manual pp. 120-127, 131-135): the engine's `project.*` commands,
which MCP and Lua have as they are, and the File menu and the start screen in the UI. Backups and self-contained
projects are in [backup.md](backup.md).

## Engine

The project model keeps the project's file (`project.location`) and whether the project changed since it was last
saved, opened or started: `project.revision` has `modified`. The commands are in `projectmodel.cpp` (save, load, new)
and `projectfiles.cpp` (the rest); none of them is an undo step.

- **New.** `project.new` starts an empty project with the default busses, or with `template` a copy of that project
  template. Either way it has no file until it is saved, and the undo history is cleared. With `folder` it is made in
  that project folder (#2924), which is created if it isn't there: `project.location` has it as `folder` and its
  `Audio` as `mediaFolder` from the start, so recordings, imports, conversions, renders and freeze files go into it
  before the first save. Without it they go into a folder of the user's until then ([backup.md](backup.md)). A template
  name must be a
  file name, as for `project.saveTemplate`, so that only templates in `Project Templates` open. A template that can't be
  loaded as it was saved opens with warnings, as a project file does (below).
- **Open.** `project.load` opens a DAWproject file. Media files embedded in it are extracted next to it, into
  `<name> media`. A file that is there already with the entry's size and CRC-32 stays as it is, write time included,
  so that opening the project again doesn't write over files that are playing; one with other content stays too, as a
  project may play it, and the entry goes beside it under a numbered name (`2-kick.wav`, `ZipReader::holds` and
  `Importer::freeTarget` in `engine/dawproject/dawproject.cpp`). A file that a load of this run extracted or read for
  its CRC-32 isn't read again while it keeps its size and write time (#1827): the CRC-32s are kept in memory, so the
  first load after a start reads the files once more. `media.cleanup` lists and removes the numbered files and others
  that nothing uses any more ([pool.md](pool.md)).
  Nothing is extracted outside that folder (#3277): an embedded file's name must be a plain relative path, so one that
  is empty, starts with `..` or has a root is refused as "unsafe media path", a root directory without a drive
  included (`/Users/x` or `\Users\x`, which Windows doesn't count as absolute and would put on the folder's drive).
  Before anything is looked at or written, `Importer::resolvedPath` also checks that the normalized target is inside
  the media folder (`isInside`). This holds for the files `project.xml` names, where the load fails, and for the media
  files, freeze files and track pictures GNUbase's entry names, where the project opens from its `project.xml` with a
  warning, as for any other damage to that entry (`embedded files with a rooted path are never extracted outside the
  media folder` in `tests/dawproject_tests.cpp`).
- **Media in the project file or beside it** (#2882). `project.save` and `project.saveNewVersion` copy the media files,
  freeze files and track pictures into the file (`audio/`, `freeze/` and `pictures/` in it), or with `embedMedia` false
  refer to them where they are: relative to the file if they are in its folder, so that the folder can move, else by
  their absolute path (External in the pool). The File menu saves without them, as the reference does, whose
  self-contained copy is Back up Project: a save then writes only the project, however much audio it has, and opening
  it extracts nothing. The user setting `project.embedMedia` (Copy Audio into Project Files, General page, off) has the
  File menu copy them, for a single file that another DAWproject application opens. `project.save` itself copies them
  unless told otherwise. A file with its media in it opens as before; saved without them, it refers to those that the
  load extracted into `<name> media`.
  The first save without them refers to the recordings in the user's folder until its job has copied them into the
  project folder. That job then has `project.saveCopies` write the file once more, as it was saved but referring to the
  copies, also when another project was opened meanwhile, unless the file was saved again or changed since; and if
  nothing else changed, the project counts as saved.
  As versions and auto saves refer to the same files, `media.cleanup` and the deletion of an unfrozen track's freeze
  files keep what the project's file, a project file in the project folder or an auto save in its `Auto Saves` refers to
  (`filesReferredBy`). The deletion also keeps what those in the folder that the freeze file belongs to refer to, such
  as the original's after Save As into another folder.
- **A failed save keeps the old file.** The project is written into `<file>.saving` next to it, flushed to the disk and
  only then renamed over the file (`files::replaceDurably`, which `files::writeAtomically` uses too), so that a power
  loss or a system crash leaves the old project or the new one (#3287). If writing, closing or flushing fails, as on a
  full disk or a network drive, the save fails and the project stays modified. Tempo track files and ADM exports are
  replaced the same way. Mixdowns and the export queue flush all of their files before they replace the first, and a
  video export flushes each file before it replaces the old one.
- **The transport** (#2881). Every save, also auto saves, backups and templates, writes the project cursor, the
  locators, cycle, the punch points and their lock, punch in and out, and the pre-roll and post-roll with their amounts
  into GNUbase's entry (`transport` in `gnubase.json`): the positions in ticks, the amounts in seconds. Opening a
  project gives them to the transport; a new project and a file without them start at the defaults. Changing them is no
  undo step and doesn't make the project count as modified, as playing alone moves the cursor
  ([playback.md](playback.md)).
- **Title** (#2932). `project.titleChanged` announces the project's `name`, as `project.location` gives it, and whether
  it has unsaved changes (`modified`) whenever one of them changed, whichever command did it.
- **What couldn't be loaded** (#2955). `project.load` returns `warnings`: values it repaired and data it left out, each
  with the reason; `project.reset` and, until the project is saved, `project.location` have them too. If GNUbase's own
  data (`gnubase.json`) is there but can't be used, the project comes from `project.xml`, which lacks what only GNUbase
  knows, and one warning says why: a value was refused, the entry is damaged or of an unknown format, or its checksum
  of `project.xml` doesn't match, since another application changed the file. A file without `gnubase.json`, as other
  applications write them, has no such warning. The first save over such a file, by whichever command, copies it to
  `<name> original.dawproject` next to it first (`original` in `project.save`'s result; `Song original-2` if that is
  there) and fails without the copy (`ProjectModel::keepUnreadFile`), so nothing is lost. A save as another file and
  Save New Version leave the file alone, and Close Project makes no preview for it.
- **Hosted plugins.** Whatever writes the project to a file, auto saves, new versions, templates, backups and exported
  tracks included, asks the plugins for their state first (`ProjectModel::asSaved`, #2937; how is in
  [plugin-slots.md](plugin-slots.md#what-a-plugin-changes-by-itself-2937)). A plugin that says its state changed makes
  the project `modified`, and so due for an auto save, without advancing its revision. If a plugin doesn't tell its
  state in time, the file has the last one the engine knows, the result lists the slot (`outdatedPlugins`), and the
  project stays `modified` and due for an auto save.
- **Save, Save As.** `project.save` with `path` saves the project as that file, which is then its file; without `path`
  it saves to the project's file and fails for a project that has none. The engine saves under the path as it is,
  without adding `.dawproject`, so that a script or MCP client gets the file it named; Save As in the UI adds the
  extension (see the File menu below). A media file that is missing is referred to by its absolute path instead of going
  into the file (#1567), so that a save over the file that had the last copy of its audio leaves only that path:
  `project.save`, `project.saveNewVersion`, `track.export` and `track.savePreset` list such files (`missing`), and a
  frozen track's freeze file that is missing after them (#1736). The UI's Save, Save As, Save New Version, Export
  Selected Tracks and the track preset dialog's Save say so (#1614, #1736). A save without the media lists them only
  if it replaces a file that had copies of media, since only that loses any. One that the file system can't say is
  there, such as in a folder without permission, isn't missing: the save fails. A media file that a sample editor edit
  or offline processing replaced on a clip and that no clip uses any more is left out of every saved file, and of the
  first save's and backups' copies (#2831): only undo brings it back. It stays in the open project's pool until the
  project closes, and the file itself stays on the disk. Projects may be saved on
  several threads at once, as backup jobs run beside each other and beside a save ([backup.md](backup.md)), each writing
  its own file without a lock: the ZIP entries have no time stamps (miniz is built with `MINIZ_NO_TIME`), since miniz
  takes them from `localtime()`, whose result is one static struct outside Windows. Their date and time fields hold
  zero, which is no date (month 0, day 0): ZIP readers open such files without complaint, but archive tools list the
  entries as 1980-00-00, 30 Nov 1979 or without a date, and give that date to the files they extract. Stamping the save
  time again would take a miniz that uses `localtime_r` (a patch in `ext/patches` or a fork), as
  `mz_zip_writer_add_mem_ex_v2`'s `last_modified` goes through `localtime()` too (#1425; `projects saved on two threads
  at the same time both load` in `tests/dawproject_tests.cpp`, which the tsan job runs).
- **Save New Version.** `project.saveNewVersion` saves the project next to its file with the next number, as the
  reference does: `Song-01.dawproject` after `Song.dawproject`, and after `Song-02` the number after the highest
  `Song-NN` in the folder. The project goes on with the new file; the earlier versions stay. Numbers of more than nine
  digits aren't versions. Only `.dawproject`, in any case, is taken for the extension: a file `Song v2.1` that
  `project.save` saved as named gets `Song v2.1-01.dawproject`. Dots and spaces at the end of the name, which Windows
  drops and `project.save` keeps on Linux and macOS, go before the extension is taken off, so `Song.dawproject.` gets
  `Song-01.dawproject` (#706; `projectFileStem` in `engine/media/backup.h`, which auto saves, backups, the recent
  projects and the folder `<name> media` that `project.load` extracts embedded media into are named with too, so that
  `Mix v2.1` and `Mix v2.2` don't share `Mix v2 media`, #798). A name of nothing but dots and spaces, which Linux and
  macOS keep, is `Untitled`. Files in the folder count as versions whatever case
  their name and extension are written in (`song-03.DAWPROJECT`), since the file systems of Windows and macOS don't tell
  them apart and the next version would otherwise overwrite one. That comparison folds ASCII letters only, while those
  file systems fold other letters too (`übung-05` is `Übung-05` there) and macOS also takes the ways Unicode can write
  an accented letter for one name. Such versions don't count for the next number, but they aren't overwritten either:
  Save New Version goes on to the next number while the file system says that number's file exists.
- **Revert.** `project.revert` opens the project's file again, which discards every change since it was saved. The
  audio files recorded or created since then stay, unless `deleteNewFiles` is true: it removes them from the disk, with
  their peak files, and returns them (`deleted`, and `failed` for those that couldn't be removed). Nothing undoes that.
  With `files`, which the app fills with the files its question named, it removes only those of them that are still new,
  so that a render that finishes while the question is open stays. As with every other way to close a project without
  saving it, files that renaming their clips renamed since the save get their saved names back, and while an export, a
  render or a backup reads them, another job writes files or a recording runs, the project can't close
  ([pool.md](pool.md)).
- **New files** (reference manual p. 135). `project.newFiles` lists them: the files in the folders `Audio` and `Freeze`
  of the project folder that GNUbase wrote (recordings, renders, freeze files, and the copies that conversions and
  imports make) and that came into the project since it was last saved or opened. Each recorded step adds what it brings
  in, so a take that was undone, or left the undo history, stays listed. A file that something else made, or that was
  there before the save, such as an original that the user put into `Audio` or a mixdown exported before the save, is
  never listed: `AudioFileWriter` and the copies note what they write (`noteWrittenFile`), and each save and open makes
  those notes older ones (`ageWrittenFiles`). An older note counts only for a step that the engine posted itself, which
  brings in what a job or the recorder wrote: a recording or render that runs during a save, a file completed while the
  save runs, and the files that a job wrote before a save and brings in after it are all listed. A file that such a step
  uses where it is, as `audioFile.import` and `media.locate` can, has its older note dropped. An export made after the
  save and imported from where it is does count. Nor is a file listed that the saved project uses (also a missing one,
  whose name a new file may take), one that a template or a track archive (`track.export` with `copyMedia` false) saved
  since refers to, or one outside those folders, such as a render into a chosen folder. The same holds for the files
  that an OMF or an AAF file exported since refers to where they are (`omfFile.export` and `aafFile.export` with
  `embedMedia` and `copyMedia` false; what they embed, copy or rewrite are other files), and for what the new projects
  of `arranger.flatten` with `embedMedia` false play, freeze files included ([omf.md](omf.md), [aaf.md](aaf.md),
  [arranger.md](arranger.md)). The engine keeps the list in memory, from each save and open. A project without a file
  has new files if it was made in a project folder.
- **Close** (reference manual pp. 132-133). `project.close` discards unsaved changes, as `project.new` does, and leaves
  an empty project without a file, which stands for no project open. With `deleteNewFiles`, and `files` for those the
  user saw, it deletes the project's new files, as `project.revert` does. It stops a playing project preview and the test
  signal. With the user setting `project.createPreviewWhenClosing`, a project with a file and no unsaved changes first
  gets a new preview and is saved (`previewSaved`). Only Close Project does that: opening another project, New Project
  and Quit make no preview. A project with unsaved changes isn't written, so that the changes the user discards don't
  end up in its file, and neither is one without a file, or one that misses a media file, freeze file or track picture
  it uses, whose embedded copy saving would drop, or one whose file has GNUbase data that couldn't be read; the file
  keeps its media in it or refers to them, as it did. A preview that can't be made, such as of a project without audio,
  doesn't keep the project open. One through external hardware plays in real time and the command waits for it, at most
  30 seconds, so closing takes those seconds longer (p. 133); it needs a running device.
- **Recent projects.** Every file saved (not auto saved) or opened becomes the first of the recent projects, at most 10,
  kept in `recent-projects.json` in the settings folder ([settings.md](settings.md)), so they are the user's, not the
  project's, and several GNUbase processes add to the list without losing each other's entries (`Store::modify`).
  `project.recent` lists them with their names, which the start screen shows, and whether each file is still there;
  `project.forgetRecent` removes one, or all; a file saved or opened is the first again, and saving, opening,
  forgetting, renaming or deleting a project file announces the change with `project.recentChanged`. A name is the one
  versions take (`projectFileStem`): `Mix v2.1` for a file `Mix v2.1`, `Song` for `Song.dawproject.` (#798).
- **Templates.** `project.saveTemplate` saves the project as `Project Templates/<name>.dawproject` in the settings
  folder; `project.templates` lists them by name, and `project.new` with `template` starts from one.
  Templates refer to their media where they are instead of copying them (the reference asks to remove the clips from the
  pool first). The project itself, its file and whether it is saved don't change. A template name must be a file name on
  every platform, as a backup's name must ([backup.md](backup.md)): not ending in a dot or a space and not a name that
  Windows keeps for a device (`NUL`, `com1.mix`). Opening a template doesn't refuse such a name, so that one saved
  before they were refused still opens. `project.saveTemplate` takes the template's `description` and `category`
  (`recording`, `production`, `scoring`, `mastering` or `more`), the Save as Template dialog's Content Summary and
  Template Category attributes (reference manual p. 127), and `project.templates` lists them, empty for none. The
  description is the Comment of the file's `metadata.xml`, which other DAWproject applications read too, and the
  category goes into `gnubase.json`; both stay with the file when it is renamed or copied. The manual doesn't name the
  categories, so these are a first choice. `project.renameTemplate` renames a template to another file name that no
  other template has (one that differs only in case is the same template where the file system folds case), and
  `project.deleteTemplate` deletes its file; both find templates as `project.new` does.
- **User locations.** The user setting `hub.userLocations` lists the folders where the user keeps projects (reference
  manual pp. 123-124). `project.inLocations` lists their projects: the `.dawproject` files in each location and in the
  folders directly in it, since each project has a folder of its own, by location in the setting's order and then by
  file, each with the name `project.recent` gives it, its location and `modified`, when the file was last written in
  seconds since 1970 (UTC), which `project.templates` gives too. Deeper folders aren't searched, and a location
  that isn't there has none. On the Projects page, each user location is a list of its own, headed by its path.
- **The Projects page's lists.** The user setting `hub.projectsPageOrder` gives the order the Projects page (the start
  screen) shows its lists in: `templates` (the templates), `recent` (the recent projects) and each user location of
  `hub.userLocations` by its path (reference manual pp. 124-125: the Hub Settings' Move Up and Move Down reorder the
  lists themselves, not the projects in a list, whose order is what each list's Sorting Options set). Lists that aren't
  in the setting show after those that are, the two fixed ones first, then the user locations in `hub.userLocations`.
  The user setting `hub.sorting` holds each list's Sorting Options (pp. 122-123) by the same keys: `name` sorts a list
  by name, ignoring case, `date` the recent projects by when they were opened, as `project.recent` lists them, and the
  others by `modified`, the newest first each; without an entry the recent projects go by date and the others by name.
  `hub.templateCategory` is the category the templates are filtered for, empty for all. The manual doesn't say which
  orders the Sorting Options offer.
- **Renaming and deleting project files.** `project.renameFile` renames a `.dawproject` file in its folder to another
  file name that no file there has (one that differs only in case is the same file where the file system folds case),
  and `project.deleteFile` deletes one; the recent projects that name it follow, to the new file or out of the list.
  The project folder, its media and the `<name> media` folder that a load extracted into stay: the reference manual
  (p. 122) doesn't say what else goes, and they may be shared with other versions of the project. Both refuse the open
  project's file, which Save As renames.
- **Project previews** (reference manual pp. 122, 132-133). `project.createPreview` renders a 5-second stereo mixdown of
  the main mix from a middle section of the project (from the start for a project shorter than that) offline through the
  audio engine, on the timeline also in arranger mode, skipping the main mix's path latency (plugin slots, strip
  look-ahead and the longest path into it) as a mixdown export does, so its first frame is the preview start's sample,
  and keeps it for the next save; it needs the device at the project's sample rate, a stereo output bus as the main mix
  and audio to play, and it is refused while recording or counting in. With an external effect that isn't bypassed or an
  active external instrument on the way to the main mix it renders in real time through them (p. 133), as a job
  `project.createPreview` whose progress the window shows with Cancel; its end gives the project the preview with the
  internal command `project.finishPreview`, unless another project was opened meanwhile
  ([external-hardware.md](external-hardware.md)). It is not an undo step but counts as a change, as the project file
  changes.
  `project.removePreview` takes it away, and `project.save` and `project.saveNewVersion` write what is there: a GNUbase
  entry `gnubase-preview` in the container (a fixed header with the sample rate, the channels and the frames, then
  interleaved 32-bit float samples), which other DAWproject applications ignore. `project.load` and `project.revert`
  read it back; auto saves and templates don't carry a preview. `project.recent` says which files have one (`preview`).
  `project.playPreview` plays the preview of a project file through the device's first two outputs, resampled from its
  rate with linear interpolation, without opening the project; only one plays, and a new one replaces it. It stops at
  its end, `project.stopPreview` stops it earlier, and the hub stops it when it closes. `project.preview` says whether
  the open project has one, whether one plays and which file it came from; `project.setPreviewStart`,
  `project.createPreview`, `project.removePreview`, `project.playPreview` and `project.stopPreview` announce the change
  with `project.previewChanged`. The manual doesn't say how a preview's playback stops beyond its being five seconds
  long. `project.setPreviewStart` sets where the preview starts, at the project cursor without a position or at
  `position` in samples: the Project menu's Set Preview Start to Cursor. The start is saved with the project (its
  `previewStart`) and counts as a change, as the project file changes, but it isn't an undo step;
  `project.createPreview` then renders from it instead of from a middle section, and `project.preview` reports it as
  `start`, null without one. Create when Closing Projects toggles the user setting `project.createPreviewWhenClosing`:
  with it, Close Project creates a preview and saves it with the project file, only for a project without unsaved
  changes; opening another project, New Project and Quit make none (see Close above).
- **Auto save.** `project.autoSave` saves a copy of a project that changed since it was last saved or auto saved into
  the folder `Auto Saves` of its project folder as `<name>-01.bak`, `<name>-02.bak` and so on, up to the user setting
  `project.autoSaveFiles` (5), after which the oldest is overwritten. The name is the one versions take: `Song` for
  `Song.dawproject` and `Song.dawproject.`, and the whole name of a file without the extension, so that `Mix v2.1` and
  `Mix v2.2` don't share their auto saves. A project without a file goes to `Auto Saves` in
  the settings folder, named after the project and numbered in a series of its own, as the reference numbers unsaved
  projects (`UntitledX-xx`, pp. 134, 1608): `Untitled1-01.bak`, `Untitled1-02.bak`, and `Untitled2-01.bak` for the
  next untitled project, the first series that no file in the folder has yet, in any case (#635). So one untitled
  project, or one opened from an auto save, never overwrites another one's auto saves, which may be the ones the user
  wants to recover, also after a restart. The series stays while the project is untitled and keeps its name; a new or
  opened project, or a new name, starts another. A series goes once its project is saved as a file, which auto saves
  next to it then, and at an untitled project's first auto save every `.bak` there older than a week goes (#2142;
  the manual only rotates the files of a series): a series the user may still want to recover stays for a week after
  its last auto save, and the folder doesn't fill up with the projects that were never saved. Two GNUbase processes
  that share a settings folder can pick the same free series. Without a settings
  folder an untitled project isn't auto saved. Auto saves don't copy media and don't save the project: it stays
  modified, and its file stays as it is.
  The engine's clock (`engine/clock.h`) ticks every 30 seconds on a thread of its own, and each tick
  posts `project.autoSave` with `due`; that saves only when the user setting `project.autoSave` is on (the default)
  and `project.autoSaveInterval` minutes (15) have passed since the last save, opening or auto save, and stays out of
  `engine.commandLog` when it saves nothing. Auto saves read the time from the same clock (`Engine::clock`, which
  others can only read; only the engine starts and stops it, and tests move it with `Engine::advanceClock`).
- **Failed auto saves**, such as when `Auto Saves` can't be made or the disk is full, count as auto saves for the
  interval, so that they are tried again only after it instead of every 30 seconds. Each one emits
  `project.autoSaveFailed` with the file and the error, although the command fails (`Engine::broadcast`, so the event
  names no request), and `repeated`: whether the last auto save failed for the same reason, and none succeeded and the
  project wasn't saved or opened since. The reason is the error without the auto save's file, which the error names
  and which changes as auto saves take turns. A due auto save whose failure is repeated stays out of
  `engine.commandLog` and the error log (`CommandContext::failQuietly`), so that a project that can't be auto saved for
  days doesn't push the user's own commands out of the log's 256 entries, while a new reason, such as a full disk after
  `Auto Saves` couldn't be made, is logged. A client's own failing `project.autoSave` without `due` is always in the
  log and fails with the reason.
- **Opening an auto save.** `project.load` opens an auto save (a `.bak` in a folder `Auto Saves`, in any case on every
  platform, since Windows and macOS open other case as the same file) without a file and as modified, and it isn't a
  recent project (#484). So Save asks for a path instead of overwriting the auto save, there is nothing to revert to,
  `project.location` has no folder and no media folder (media aren't copied to `Auto Saves/Audio`), and its next auto
  saves go to the settings folder's `Auto Saves` like those of other untitled projects instead of
  `Auto Saves/Auto Saves`. `project.location`'s `autoSaveOf` names the project file it was made of, next to
  `Auto Saves` and named as the auto save without its number (null for an untitled project's auto save), and Save
  proposes that file, where the OS's dialog asks before it replaces it (#635). Saving it as the project's file makes
  that its file and project folder again. The reference manual doesn't say what opening an auto save does; it calls auto
  saves copies of the project file (pp. 134, 1608), and going on as the project file next to `Auto Saves` would
  overwrite that file on Save with what may be an older copy that the user only wanted to look at. A `.bak` elsewhere
  isn't an auto save and opens as the project's file.
- **Project folder.** The folder of the project's file, or the one a project without a file was made in. GNUbase puts the media folder `Audio` ([backup.md](backup.md))
  and `Auto Saves` into it; the other folders of the reference (Edits, Images) come with their features. Track
  pictures go into the project's media folder, as freeze files do ([mixer-window.md](mixer-window.md)).

## UI

`ui::ProjectFiles` (`src/ui/projectfiles.h`) adds the File menu's commands as UI commands with the reference's keys
(manual pp. 1564-1565), and `app::AppUi` gives them to the main menu ([main-menu.md](main-menu.md)):

| Item | Command | Keys | What it does |
|---|---|---|---|
| New Project | `file.new` | Mod+N | opens the start screen |
| Open... | `file.open` | Mod+O | an open dialog for a DAWproject file, then `project.load` |
| Save | `file.save` | Mod+S | `project.save`, or Save As for a project without a file. Like Save As and Save New Version it refers to the media instead of copying them into the file, unless `project.embedMedia` is on |
| Save As... | `file.saveAs` | Mod+Shift+S | a save dialog, then `project.save` with the path (`.dawproject` added unless the name ends with it, in any case: `Song v1.2` is saved as `Song v1.2.dawproject`, `Mix.DAWPROJECT` as it is; dots and spaces at the end of the name go first, as Windows drops them and the dialogs of Linux return a name as typed: `Song.` and `Song.dawproject.` as `Song.dawproject`). A name of nothing but dots and spaces is `Untitled.dawproject`. A name that Windows keeps for a device, such as `NUL`, is saved as the user chose it: with the extension it is a file like any other on Linux, macOS and Windows 11. If the file saved to isn't the one the dialog named and is there, GNUbase asks before it replaces it (`replace-file.rml`, #798), as the dialogs of Linux ask about the name as typed: `Song.` or `Song` next to `Song.dawproject` |
| Back up Project... | `file.backup` | | a folder dialog, then the Back up Project Options dialog, then `project.backup` into it ([backup.md](backup.md)) |
| Save as Template... | `file.saveTemplate` | | the Save as Template dialog (`save-template.rml`) for the name, then `project.saveTemplate` |
| Save New Version | `file.saveNewVersion` | Mod+Alt+S | `project.saveNewVersion`, or Save As for a project without a file |
| Close Project | `file.close` | Mod+W | `project.close`, then the start screen in the main window, unless Open Hub When Closing Projects (the user setting `hub.openWhenClosingProjects`) is off |
| Revert | `file.revert` | | `project.revert`, after asking about new files; disabled while the project has no file |
| Quit | `file.quit` | Mod+Q | quits GNUbase |

- **Recent Projects submenu.** File > Recent Projects (`#recent-projects-menu`) lists the recent projects that still
  exist, in `project.recent`'s order, newest first, showing each project's name, and is disabled while there are none
  ([main-menu.md](main-menu.md)). Choosing one opens it through the same unsaved changes question and load path as File
  > Open and the start screen (`ui::RecentProjectsMenu`). It follows saves, opens, new projects and projects forgotten
  elsewhere.
- **Window titles** (#2932). The main window's title is the project's name and Kuhbeat, `Song - Kuhbeat`, with `*` after
  the name while the project has unsaved changes; every other window has its own title and then the project's,
  `Mixer - Song*`. `ProjectFiles` follows `project.titleChanged` and gives the shell what makes a window's title of its
  own (`Shell::setTitles`, the texts `window.mainTitle` and `window.title`), also for windows opened later. `ui_windows`
  lists the titles.
- **Project files from outside** (#2931, reference manual p. 131). `gnubase Song.dawproject` opens the project as
  `--project` does, so that Open with and a double click in a file manager can start GNUbase with it; a second file is
  refused. The Linux packages' desktop entry takes a file and has the MIME type `application/x-dawproject` for
  `*.dawproject` ([packaging/obs](../../packaging/obs/README.md)). A `.dawproject` file dropped anywhere on the main
  window opens as File > Open's file does, with the unsaved changes question; the first of several does, and other
  files dropped with it aren't imported. It closes the start screen; while another project dialog is open, nothing
  happens.
- **New files on Revert.** After the unsaved changes question, `file.revert` asks `project.newFiles`. If there are
  any, the dialog `revert-files.rml` names them and asks: Delete and Keep both revert, with and without
  `deleteNewFiles`; Cancel or Escape leaves the project and the files as they are. Without new files it reverts at once.
  A project made in a folder and never saved leaves its recordings there when it goes, by Close, Open, New Project or
  Quit: once the user discarded its changes, the same dialog names them under Unsaved Changes. Delete closes the
  project with `project.close`'s `deleteNewFiles` first, Keep leaves them, Cancel keeps the project open. Files that
  couldn't be deleted show in an error, and Open, New Project or Quit goes on once it is closed.
- **Load warnings.** Whichever client opens a project or a template, the warnings of `project.reset` show in the main window in the
  dialog `load-warnings.rml`, and those of a project given on the command line as the UI starts (`project.location`).
- **While recording** (#3289). Whatever asks about unsaved changes ends a running recording first and waits for its takes
  (`recording.finish`, [recording.md](recording.md)), so that the question is about them too; after Cancel the project is
  open with the take, and the transport stands. With Lock Record on, an error says that recording is locked, and nothing
  closes. If the recording failed or lost input, the message about it is read first, and one that couldn't be ended in
  time says that its files stay in the record folder. A signal ends the recording too, locked or not, so that the auto
  save has the take. A backup that is to open itself is refused meanwhile, also when no file was renamed since the
  project was saved: it would replace the project and drop the running take, as neither the recording nor its takes
  advance the revision that `project.load` checks. The backup stays unopened and says why (#3323).
- **Unsaved changes.** Opening a project (Open, the start screen), creating one, closing, reverting and quitting first
  ask `project.revision`; if the project is modified, the dialog `discard-changes.rml` asks whether to discard the
  changes, and only Discard goes on. A question that waited for another dialog to close asks `project.revision` again
  once it opens, so it never asks about changes that are gone: if the project was saved meanwhile, the question closes
  unanswered and the command runs at once (#985). Quitting asks the same however it is asked for: File > Quit, the main
  window's close button or Alt+F4, and the OS's quit request (the macOS app menu's and the Dock's Quit), which
  `Shell::onQuitRequest` hands to `ProjectFiles` instead of quitting at once. A project dialog that is open then, such
  as the start screen, closes as cancelled first (`ui::closeDialog`, as its Cancel button would), and the questions and
  start screens that wait for it go too, so that the quit question is next instead of one of them; an error that waits
  stays, as what it says may bear on the answer (#985). One question answers every quit request that comes while it is
  coming or open: SDL follows the close request of the last visible window with its own quit request in the same step,
  and the user may close the window again while the question waits. After Cancel the next request asks again, even when
  the Cancel came before the engine answered the question's second look at `project.revision` (#1454), and so it does
  when the question went unanswered with its window, such as a panel's own window where File > Quit's key asked. The
  window with the question comes to the front, restored if it is minimized (`Shell::raise`), when the question opens and
  again for each request that finds it open, so that a request never seems ignored (#615, #688). SIGINT (Ctrl+C in the
  terminal GNUbase runs in) and SIGTERM ask no question, as nobody may be there to answer it (an OS shutdown, a service
  manager): with unsaved changes, GNUbase writes an auto-save backup as a timed auto save does, never over the project
  file, and quits (`Shell::onSignalQuit`, `ProjectFiles::quitOnSignal`; SDL's signal handlers are off, the window system
  handles them).
- **Lost display server (Linux, #3408).** When the Wayland compositor or the X server goes away, every window goes with
  it, so Kuhbeat does what it does on SIGTERM: it auto saves unsaved changes and quits. A thread watches the connection's
  socket (`ui/displaywatch.h`), which the server's end closes, and the window system sends `WindowEventKind::DisplayLost`.
  From then on the shell draws nothing, and the window system asks SDL for no more events. SDL's Wayland driver sends a
  quit request of its own, which would ask the unsaved changes question in a window that nobody sees; it is dropped.
  The UI can't always do it: a graphics driver may wait for the server forever in the middle of a frame, as NVIDIA's
  does on Wayland, and Xlib ends the process at its next call, before anything is saved. So the UI thread stops there
  (`XSetIOErrorHandler`), and if the process still runs 5 seconds after the loss, the watch's thread ends the recording
  and auto saves through the engine API itself (`quitWithoutUi` in `app/windowed.cpp`). Either way the process ends
  without closing its windows, as what is left of them may crash or wait for the server. A plugin host that goes with
  the server leaves its plugins' last known states to the auto save ([plugin-recovery.md](plugin-recovery.md)).
  `--headless` has no display server.
- **Start screen.** `start-screen.rml`, the minimal version of the reference's hub: the templates with Create, Create
  Empty Project, the recent projects that are still there with Open, and Open Other..., which asks for a file. A double
  click on a row, or Enter while its list has the focus, does what the list's button does. File > New Project opens it,
  and the app at its start when no project was given on the command line. A right click on a list selects the row under
  the mouse and opens the list's context menu (reference manual pp. 122-123): Remove from List and Clear List for the
  recent projects (`project.forgetRecent`), Rename... and Delete... for the templates. Rename asks for the new name in
  the Save as Template dialog, titled Rename Template, and Delete asks first (`delete-template.rml`), as its file is
  gone for good. The items for a row are disabled when the click was on no row. Each item closes the start screen, which
  opens again once the item is done, also after Cancel or an error, but not when quitting closed the dialog. Show in
  File Explorer (Show in Finder on macOS, Show in File Manager on Linux), in every list's menu, shows the row's file
  selected in its folder and leaves the start screen open: Explorer's `/select`, `open -R` on macOS and the
  freedesktop.org file manager interface (`org.freedesktop.FileManager1.ShowItems` through `dbus-send`) on Linux. Where
  that can't start, the folder opens as the script console's folders do (`AppUi::openExternallyWith`); a Linux desktop
  with `dbus-send` but no file manager of that interface shows nothing. Tests catch it with `AppUi::revealWith`. Play
  Project Preview in the recent projects' menu plays the selected file's preview without opening the project
  (`project.playPreview`) and leaves the start screen open; it is disabled for a project without a preview (`preview` in
  `project.recent`). Closing the start screen stops the preview it plays (`project.stopPreview`). Each
  user location has a list of its own, headed by its path, with its projects of `project.inLocations`, which Open, a
  double click or Enter open as the recent projects do. Rename... and Delete... in the menus of the recent projects and
  of the user locations ask as the templates' do, under the titles Rename Project and Delete Project, and rename or
  delete the project's file (`project.renameFile`, `project.deleteFile`). The start screen builds its columns from
  `hub.projectsPageOrder`: one per list, in that order. Its audio settings section (reference manual p. 121) has the
  Audio Driver select, filled from `audio.devices` with the current device of `audio.get` selected, which sends
  `audio.setDevice` for the chosen one with `remember`, so that it becomes the settings `audio.backend` and
  `audio.device` the app opens at its start, the Control Panel button, which sends `audio.controlPanel` and is
  disabled while the current driver has no control panel, and Play Test Signal with the Output Level meter (p. 122).
  `audio.testSignal` plays the test signal, a 1 kHz sine at -20 dBFS (the manual doesn't say which signal), on the main
  mix's device outputs, added after the auditions and before the master meter measures them, while the transport
  stands too; it only switches on, and only plays, while a stereo output bus is the main mix, and `audio.get`'s
  `testSignal` says whether it plays and whether it is available. Play Test Signal is checked while it plays and
  disabled while it isn't available; while it plays, the Output Level meter shows the peaks of the main mix's first two
  channels, read once a frame through the UI's meter reader, which reads nothing while no test signal plays, and silence
  once it is off. Closing the start screen switches the test signal off. Select Stereo Output (pp. 121-122) lists the
  device's outputs in pairs from the first, as the hardware bus presets pair them, without hidden ports, and selects
  the pair of the main mix (`audio.ports`' `mainMix` and its `busses`), or an empty option when the main mix is on
  none; like Play Test Signal it is disabled without a stereo output as the main mix, and it only picks stereo pairs,
  other output configurations being the bus commands' work. Choosing a pair gives the main mix those ports
  (`bus.set`). With a project open that is one undo step of the project. Without one, as when GNUbase starts (the
  engine's project is still the one the UI started with, without a file and unchanged), it sets the output that new
  empty projects take (p. 120): the change also goes into the user's Default output preset if there is one
  (`bus.savePreset`), and `project.new` starts the project over with it, so that it stays unchanged and creating a
  project doesn't ask to save it; the busses of the project `project.new` replaces are the last used bus
  configuration, which new empty projects take without a Default preset.
- **Open Last Project on Startup** (p. 1609). With the user setting `project.openLastProjectOnStartup` on (General
  page, [preferences.md](preferences.md)), the app at its start opens the most recent of `project.recent` instead of the
  start screen, when started without a project on the command line and the project's file is still there. Without a
  recent project, or when its file is gone, the start screen shows as before. File > New Project, Open and the start
  screen's actions don't use the setting.
- **Project location** (reference manual pp. 120, 122, 124). Create and Create Empty Project ask for the project's
  folder in a folder dialog (Select Project Folder) and make it, unless the user setting `hub.useDefaultLocation` is on:
  then the project goes into `hub.projectFolderName`, or `Untitled` without one, in `hub.defaultLocation` without
  asking (a Default Location left empty asks too). Cancel goes back to the start screen and creates nothing. The folder
  goes to `project.new` as `folder`, and Save and Save As propose a file named after it in it, `Song/Song.dawproject`.
  Saved elsewhere, the project takes its media along, as the first save's copies. A project made without `folder`, such
  as through MCP or Lua, has none until it is saved, and Save proposes `Untitled.dawproject`. Scripts save it where they want with
  `project.save`'s `path`. With the user setting `project.runSetupOnCreateNewProject` on (General page, p. 128),
  creating a project in the start screen opens the Project Setup dialog for it ([project-setup.md](project-setup.md));
  Cancel leaves the new project as it is.
- **Sorting Options and templates.** Each list of the start screen has its Sorting Options select at its foot, after
  its buttons so that Tab still goes from a list to its buttons: Name and Last Opened for the recent projects, Name and
  Date Modified for the others, which set `hub.sorting` and sort the list at once. The templates' column also has the
  category filter, All or one category (`hub.templateCategory`). A template's row starts with its category's icon
  (p. 123, `resources/icons/template-*.svg`, and `general-more.svg` for More). Save as Template (`save-template.rml`)
  asks for the template's Description and Category besides its name; the start screen's Rename... hides them. Sorting or
  filtering a list again keeps its selected row on the same file, or selects none when that file is filtered out.
- **Hub Settings.** The start screen's Hub Settings... button opens `hub-settings.rml` with the hub's user settings
  (none of them preferences): Use Default Location, Default Location (Browse... asks for it in a folder dialog), Project
  Folder Name, Display File Paths and Template Descriptions (`hub.showFilePaths`: the projects show their file and the
  templates their description under their name) and Show Project Location on Projects' Page (`hub.showProjectLocation`:
  the start screen shows the three Project Location fields too, and what they hold becomes the settings as it closes,
  before it creates the project) and Open Hub When Closing Projects (`hub.openWhenClosingProjects`, on by default: Close
  Project opens the start screen, p. 125), and under Projects and User Locations the lists of the Projects page in one
  list: Recent Projects, Project Templates and each user location of `hub.userLocations`, in the order
  `hub.projectsPageOrder` gives. Add User Location... asks for a folder in a folder dialog and adds it at the end,
  unless it is in the list already, and selects it, Remove User Location takes the selected user location away, and
  Move Up and Move Down move the selected row, which reorders the lists on the Projects page (pp. 124-125). OK sets
  them, `hub.projectsPageOrder` and `hub.userLocations` in the rows' order, Cancel keeps them; either opens the start
  screen again, whose columns then come in that order. Its title, headings, labels, buttons and fixed list names come
  from the string table (`hub.*`, `start.*` and `common.*`), as do the titles of its Browse... and Add User Location...
  folder dialogs ([localization.md](localization.md)); user locations stay user data in the list. Show Web Content has
  nothing to show.
- **The Project menu's Project Preview items** (reference manual pp. 132-133). Create sends `project.createPreview` and
  stays enabled whether or not Create when Closing Projects is on; Set Preview Start to Cursor
  sends `project.setPreviewStart` without a position; Remove sends `project.removePreview` and is disabled
  while the open project has no preview (`available` in `project.preview`), which the UI follows through
  `project.previewChanged` and `project.reset` too. Create when Closing Projects is a toggle that sets the user setting
  `project.createPreviewWhenClosing` and shows its state from `settings.changed`, so MCP and Lua change it the same way.
- **File dialogs** are the OS's (`Shell::showFileDialog`). UI tests switch them off (`Shell::showOsFileDialogs`) and
  answer them with `Shell::answerFileDialog`; MCP's `ui_file_dialog` and Lua's `gnubase.ui.file_dialog` list the
  dialogs that wait and answer one the same way ([ui-automation.md](ui-automation.md)). MCP's `ui_close` and Lua's
  `gnubase.ui.close` ask to close a window or to quit as the OS does (`Shell::requestClose`, `Shell::requestQuit`).
- **Errors.** When saving, opening, reverting or backing up fails, the dialog `project-error.rml` shows the error, so
  that a failed save isn't taken for done. Backups fail mostly in their job, so `job.finished` of a failed
  `project.backup` the UI asked for shows it too. A failed auto save (`project.autoSaveFailed`) shows in the main
  window, so that the user learns that auto save stopped working: once, not at every interval, and again only when
  the engine says the failure isn't `repeated`, after a new reason or after an auto save succeeded or the project was
  saved or opened. As it comes on its own, it never keeps away a dialog of something the user does: a project dialog
  that opens meanwhile, such as a failed save's error or the unsaved changes question, takes its place, and the auto
  save's error shows again at the next failure. An auto save that fails for a new reason while the error is open
  closes it and shows its own error at once. If a modal dialog of the main window that isn't a project dialog, such as
  the fade editor, the auto fades dialog or the studio setup, is open when the auto save fails, the error doesn't open
  over it, so that it doesn't come between the user and a dialog they work in: it waits and shows as soon as the last
  of those dialogs closed or hid (GNUbase's own dialogs unload as they close, but a Lua script can hide one through
  RmlUi's plugin), unless an auto save succeeded or the project was saved or opened meanwhile, which makes it out of
  date, or a newer failure's error opened meanwhile, also one that reached the UI in the step that closed the dialog,
  which the error that waited, opening a step later, mustn't replace (#859). Modal dialogs in other windows, such as a
  panel's own window, don't keep it away. If another project dialog, such as the start screen, is open, the error shows
  at the next failure instead. The other File menu commands that read or write files use the dialog too: File > Export >
  Selected Tracks shows the engine's refusal in it, and under the title Export Selected Tracks
  (`ProjectFiles::showNotice`) the tracks an export that worked left out, `notices.exportTracksLeftOut`, and the media
  files that are missing, `notices.missingMediaFiles`, their names as user data ([track-presets.md](track-presets.md)).
- **One dialog at a time.** The project dialogs open one at a time, and one that comes while another is open waits
  for it and opens once it closed or went with its window, in the order they came (#485): the unsaved changes question
  of a project opened through File > Open's key in a panel's own window, MCP or Lua while the start screen or Save as
  Template is open, and the error of a save or backup that fails meanwhile. A waiting dialog whose window went is
  skipped, which for the unsaved changes question of a quit means the next quit request asks again. An error or notice
  whose window went while it waited shows in the main window instead, so that the failure it reports isn't taken for
  done (#985), and so does the question before Save As replaces a file, also when Save As was asked for in a window
  that went before its file dialog answered, so that the save the user asked for isn't dropped without a word (#798).
  Only a failed auto save's error doesn't wait, as above.
- The UI knows the project's file from `project.saved` and `project.reset`, which carry it (`project.reset` also
  `autoSaveOf`, as `project.location` has them), so that Save right after a new or opened project asks for a file
  exactly when the project has none, not by the file of the project before.
- **Dialogs for objects of the project close** when a new or loaded project replaces it (`project.reset`, #1464):
  object ids are per project, so OK would act on whatever has those ids in the new project, or be refused.
  `AppUi::openDialog` keeps the dialogs it opens with ids of tracks, parts or notes in their attributes (Auto Fades
  for a track, the MIDI function dialogs, the rule editor for parts, notes or a track, Add Track below a track or for
  the selected tracks, the track preset dialog for the selected tracks, Import Tracks below a track) and closes the
  ones still open. Dialogs for the whole project stay open. The articulation map setup stays too and drops its track
  ([articulation-maps.md](articulation-maps.md)).
  The event display closes its own dialogs for events or parts in the same way (Fades, Crossfade, Detect Silence,
  Spectrum Analyzer, Statistics, Set Definition from Tempo, Repeat, Tempo Detection, Calculate Tempo, audio Import
  Options; the zoom presets, Process Tempo and Process Bars stay), and the track list cancels Remove Tracks' question,
  its two chord dialogs (#1586), Render Tracks/Render Selection and Freeze Channel Options. An OS file dialog for
  objects of the project drops its answer when a `project.reset` came while it was open (`AppUi::chooseProjectFile`:
  track picture, Export Selected Tracks, pattern presets, Save Drum Map, Export Articulation Map, the sampler's Import
  Audio File and the drum machine's Load Sample, #1648); Import Tracks reads the selected track when the file is chosen.
- **Nothing stays selected** when a new or loaded project replaces it (`project.reset`, #2960): ids start at 1 in every
  project, so Delete would act on whatever has the selected ids in the new one. Every view with a selection drops its
  own, as the track list does: events, parts, the selection range and curve and automation points, markers in the
  project and markers windows, arranger, tempo and time signature events, also in the tempo track editor, the mixers'
  channels with the anchor of a Shift-click, the pool's clips and folders, and the chord pads. A mixer's locked channels
  are the new project's.

## Not yet

The reference's hub beyond the start screen, its project location, user locations, the Projects page's lists' order and
sorting, template descriptions and categories, and web content; several open projects with Activate Project; the time of
the last edit in auto save names.

Quit requests (#615): what the OS does with the question's window (the Dock's Quit with the main window minimized, a
Linux session's logout) is not checked. The tests minimize the window and read SDL's window flags on Windows and macOS
only: on Linux they run on SDL's offscreen video driver, which can't minimize a window, so there they check only that
the question opens once, in the window where it was asked.

## Checks

`tests/projectfiles_tests.cpp` covers the engine commands with an engine whose settings folder is temporary: save and
`modified`, save new version numbering (also next to versions in other case, also where only the file system folds it,
as for `übung-01` next to `Übung`, and of a file saved under a name with a dot), revert, auto save rotation, opening
auto saves (also of untitled projects and of projects whose file is gone, and under paths in other case or with `.`),
the project file they were made of, and where their media and next auto saves go, the new files that
revert lists, keeps and deletes, files whose GNUbase data can't be read (the warning, also from a template, the copy that a save
keeps and the dialog), `project.close` with and without the preview setting, Close Project
and the new files question in the app's UI, each untitled project's series of auto saves, also after
a restart and next to a series in other case, which goes once its project is saved as a file, the
untitled auto saves older than a week deleted and the younger ones kept, the engine's own auto saves once the interval
passed and failing ones with their events and log entries, also when the reason or only the file changes
(`Engine::advanceClock` moves the clock forward and returns once its tick ran, so no test waits), recent projects across
restarts and their names, the media folder a load extracts into, versions and auto saves of a file named `...` (where it
can be made), and templates (one named as a device, where it can be a file); project previews (the 5-second mixdown of
`project.createPreview` from a middle section or from the preview start that `project.setPreviewStart` sets at the
cursor or at a position and that the project file keeps, a preview refused while recording and leaving the take running,
`project.playPreview` playing the file's preview without opening its project, where it stops, `project.removePreview`,
`preview` and `start` in `project.preview`, and `preview` in `project.recent`), and the preview skips the main mix's
plugin latency (`tests/delaycompensation_tests.cpp`); and in the app's UI (`test::UiApp`, [ui-tests.md](ui-tests.md))
Save, Save As (also of a name with a dot, of one ending in a dot, of one of only dots and spaces and of one with the
extension in upper case, asking before it replaces a file the dialog didn't name, also in the main window once the
window it was asked in went, and of a device name where it can be a file, not on Windows 10) and Save New Version after
each through file dialogs, Open and Revert with the unsaved changes dialog, Save asking for a file after Open of an auto
save and proposing the project file it was made of, quitting through the main window's close button and the OS's quit
request with and without unsaved changes, a signal (SIGINT and SIGTERM) quitting without the question after auto saving
unsaved changes and without touching the project file, a lost display server doing the same
(`tests/displaylost_tests.cpp`, Linux: the watch of the connection, also over TCP, and the whole app in a process of its
own, recording, under KWin, where it is installed, and Xvfb; `tests/wayland_tests.cpp`: SDL's Wayland driver), all of
these and Close Project during a recording, also a locked, a failed and a lossy one, SDL's close and quit requests for the
last window and more
requests while the question is open asking one question (the same document stays open) that Cancel and Discard answer, a
question asked in a panel's own window that closes with it leaving the next quit request to ask again, the start
screen's buttons and double clicks, creating a project in the folder a dialog chose or in the default location and Save
proposing it there, an error for a project folder that can't be made, the Hub Settings dialog and the start screen's
Project Location fields, hidden until Show Project Location is on, setting the hub's settings, the Hub Settings' user
locations added, moved and removed and their projects opened, renamed and deleted from the start screen (with
`project.inLocations`, `project.renameFile` and `project.deleteFile` on their own), the Hub Settings moving the lists of
the Projects page and the start screen showing them in that order (with `hub.projectsPageOrder` on its own), the Hub
Settings pseudo-mode audit with a recent project, a template, a user location and both folder dialogs' translated
titles, Save as Template's description and category, the start screen's Sorting Options and template category filter
sorting and filtering its lists, a user location's too, with the selected row kept on its file, and keeping them in
`hub.sorting` and `hub.templateCategory`, the templates' descriptions under Display File Paths and Template Descriptions
(with `project.templates`' `description`, `category` and `modified` on their own), the start screen's Audio Driver
select choosing the device of `audio.setDevice` and remembering it and its Control Panel button being disabled for a
driver without one, its Play Test Signal switching the test signal on and off, the Output Level meter showing it,
closing the start screen switching it off and the button disabled without a stereo main mix (`tests/audio_tests.cpp`
renders the signal of `audio.testSignal` on its own), its Select Stereo Output changing the main mix's ports of the open
project as an undo step and, without a project open, of the project new empty projects take and of the Default output
preset, offering no pair with a hidden port and the ports' Show As names, disabled without a stereo main mix (with
`audio.ports`' `mainMix` on its own), the recent projects' Play Project Preview playing a preview without opening the
project, disabled without one, and closing the start screen stopping it, the Project menu's Project Preview items
creating and removing a preview, setting its start to the cursor, Remove disabled without one and Create enabled while
Create when Closing Projects is on, which the toggle sets and shows, the templates' category icons, Show in File
Explorer in the lists' menus showing the row's file, its context menus removing recent projects and renaming and
deleting templates (with the engine's `project.renameTemplate` and `project.deleteTemplate` on their own), a failed
rename's error opening before the start screen again and quitting while they ask not opening it again, Save as Template
and Back up Project, and the error dialog for a failed save and backup, and for failed auto saves: once per reason and
again after File > Save, in place of the open error when the reason changes, at the next failure if another project
dialog kept it from showing, once the auto fades dialog and the studio setup over it closed or a modal document hid,
without another failure, not in place of a newer failure's error that came in the step the dialog closed, before or
after it, nor when the app ends while it waits, but not after an auto save succeeded or the project was saved or
reverted meanwhile, nor when a success follows the failure before the UI heard of either, not kept away by a modal
dialog in a panel's own window, again after the unsaved changes question or a failed save's error took its place, the
unsaved changes question and a failed save's error waiting for the start screen and Save as Template and opening in the
order they came, an open dialog that goes with its window letting the next one open, a question that waited not asking
once the project was saved meanwhile, an error whose window closed while it waited showing in the main window, a quit
request dropping the questions and start screens that wait so that its own question is next, a quit question that waits
behind an error and goes with its window leaving the next quit request to ask again, a quit question that opens after a
newer question came still answering, so that Cancel there leaves quitting working, a quit question cancelled before the
engine answered its second look letting the next quit request ask (the engine held by a test command), and with the quit
question: the error makes way for it, an auto save failing while it is open leaves it open, and the error shows at the
next failure after Cancel. File > Recent Projects lists the recent projects that still exist newest first, skips those
whose files are gone, is disabled without any, asks before it opens a project over unsaved changes, and follows saves,
opens, new projects and projects forgotten elsewhere (`tests/mainmenu_tests.cpp`). `tests/uitools_tests.cpp` checks
`ui_file_dialog` and `ui_close`, `tests/lua/ui/dialog.lua` the unsaved changes question through `gnubase.ui.close`, and
`tests/widgets_tests.cpp` `ui::closeDialog`. `tests/clock_tests.cpp` checks the clock's ticks and `advance` on their
own.

`tests/projectfolder_tests.cpp` covers projects saved without their media (the file's size, moving the folder with
frozen tracks and a picture, the first save's copies with an edit, another save and another project while they are made,
the files that other versions refer to) and projects made in a folder (recording and importing into it, saving in and
outside it, closing with and without deleting the new files). `tests/transportstate_tests.cpp` covers the transport's
state in project files, and `tests/projectfiles_tests.cpp` in the UI `project.embedMedia`, the question about a
discarded project's files, the windows' titles and dropped project files; `tests/app_tests.cpp` the file argument.

`tests/projectreset_ui_tests.cpp` opens projects whose objects have the same ids and checks that nothing stays selected
and that Delete changes nothing.

`tests/projectfiles_tests.cpp` covers startup with `project.openLastProjectOnStartup`: the start screen by default,
the most recent project opening without it when the setting is on, and the start screen again when its file is gone or
there is no recent project. `tests/preferences_tests.cpp` checks that the preference is off by default, that it is
saved in the settings file, and that the General page shows and changes it.

Project object ids stay within Lua's positive integer range. A load refuses ids at or above 9223372036854775807, or a next-id counter above it, with a clear error; the last signed integer is reserved for that counter. Allocation also refuses to pass that limit, so a project cannot create ids that scripts would receive as negative values.
