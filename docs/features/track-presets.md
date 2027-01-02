# Track presets and track import and export

Track presets, which keep the sound of one or more tracks, track archives, which keep tracks with their events, and
importing tracks from archives and other projects (#164, reference manual pp. 199-206, 238-244). Presets and archives
are DAWproject files of their own, written and read with the project file's serialization
([project-files.md](project-files.md)), so they keep exactly what a project keeps of a track, and another application
opens an archive as a project. The commands are in `src/engine/document/trackpresets.cpp`; MCP and Lua have them as
they are.

## Engine

- **Saving a preset.** `track.savePreset` `{tracks, name}` saves the sound of tracks as `Track
  Presets/<name>.dawproject` in the settings folder: of one track, or of several as a multi-track preset (p. 241).
  Audio, instrument, MIDI, group and effect tracks have presets; other types are refused. The tracks keep the track
  list's order, whatever the order of `tracks`. The file has the tracks with their channels and inserts, without events
  or automation but with their quick control assignments (not those of other tracks' parameters, p. 1012), and the
  project's busses, tempo, time signatures and fader top, and the media files of the samples
  that a sampler and drum pads play (p. 940), so that it keeps playing them when the project moves or goes; a file
  that is missing is referred to by its absolute path, as `project.save` does, so that the track can still be saved
  (#1567), and the result lists it (`missing`, #1614), which the track preset dialog's Save names (#1736). It isn't an
  undo step. A preset name must be a file name, as a template's must. MIDI tracks' presets keep their MIDI channel and
  their patch (program and bank), or with `keep` `channel` or `patch` only one of them (p. 238): the file has the other
  at its default and says which one it kept (the project's `presetKeeps`, in GNUbase's entry of the file), so that
  loading the preset leaves the other as the track has it and new tracks from it have the default. An external
  instrument's patch always comes with its instrument, whatever `keep` says. `keep` without a MIDI track among the
  tracks is refused, so a preset of audio tracks never says it keeps one. Saving announces `track.presetsChanged` with
  `name`.
- **Listing them.** `track.presets` lists the presets by name with their file and the types of their tracks, top to
  bottom, and of a preset that keeps only one of a MIDI track's channel and patch which one (`keeps`), which the Load
  dialog shows after its name ("Keys (Patch only)"). A file that isn't a readable DAWproject file is left out.
- **Renaming and removing them.** `track.renamePreset` `{name, newName}` renames the preset's file and
  `track.removePreset` `{name}` deletes it, from the settings folder's `Track Presets` directory. Renaming to the same
  name changes nothing, while a change of letter case only renames, also on file systems that ignore case; both refuse
  an unknown preset or an invalid name, and a rename onto another preset. Neither
  changes the project or the undo history. Both announce `track.presetsChanged` (with the new name for a rename).
  Media files that a load extracted next to the preset stay and `media.cleanup` removes them when nothing uses them
  ([pool.md](pool.md)).
- **Loading a preset** (pp. 239-243). `track.loadPreset` `{tracks, name}` gives tracks the preset's sound, in one undo
  step (the reference can't undo it; GNUbase can, as every edit): the pre section, the equalizer, the strip, the fader
  and pan, the inserts (copies of the preset's, which replace the track's own and the automation of their plugins, as
  Paste Channel Settings does), the delay ([playback.md](playback.md)), except on a track where a freeze locks it, the
  MIDI modifiers, inserts, sends, volume, pan, program, bank and device, the MIDI channel (`channel.set` `midiChannel`;
  of a preset that keeps only one of them, that one), the instrument with its parameters, a sampler's sample, a drum
  machine's pads with their names and samples, and for MIDI and instrument tracks the color, the quick control
  assignments, a plugin target on the track's copy of its insert ([quick-controls.md](quick-controls.md), p. 243), and
  the modulators, with their connections to the track's inserts and parameters remapped to the copies and a trigger
  track or side-chain source among the preset's tracks remapped to their copies; a side-chain source that would close a
  routing loop with the tracks' routing or the preset's other side-chain sources is left out. The samples' files are
  extracted next to the preset (`Track Presets/<name> media`), as `track.import` extracts an archive's: a file there
  with other content, as after the preset was saved again with another file of the same name, stays, as a project may
  play it, and the new one goes beside it under a numbered name (`2-kick.wav`); one with the same content (size and
  CRC-32) is used as it is, write time included, so that loading the preset again doesn't write over the files the
  project plays (#1567); `media.cleanup` removes the ones nothing uses any more (#1827, [pool.md](pool.md)). Their clips
  come into the pool (`media.added`, `clip.added`) unless it has the same clips already, so loading a preset again adds
  none, a media file with the same audio as one of the project's, as in the project the preset was saved in, shares the
  project's file, and the lanes of a drum track's patterns take the names of the pads (`pattern.changed`). Not the name,
  routing, sends, buttons or notes. The tracks must be as many as the preset's, of the same types in the same order (p.
  241): the first of `tracks` gets the sound of the preset's top track, and so on. `track.savePreset` saves no rack
  returns, but a project file put into the presets' folder may have one: a return that plays another instrument's output
  ([plugin-slots.md](plugin-slots.md)) refuses it if it has an instrument, as `channel.set` refuses the instrument, and
  otherwise keeps its output. Checked in `tests/instrumenthosting_tests.cpp`.
- **Adding tracks from a preset** (Use Track Preset, p. 199). `track.addFromPreset` `{name, track}` adds the preset's
  tracks below `track` in its folder, or at the bottom of the track list, with their sound. Outputs go to the project's
  busses with the same names, or the main output.
- **Exporting tracks** (pp. 205-206). `track.export` `{tracks, path, copyMedia}` writes a track archive: a DAWproject
  file with the tracks, a folder with the tracks inside it, their channels, inserts, events, parts, patterns, markers,
  track versions and automation, and the project's sample rate, busses, tempo, time signatures and fader top, so that
  positions, volumes and routing mean the same there. `copyMedia` (default true, the reference's Copy Media Files)
  embeds the media files in the archive; false refers to them where they are (Reference Media Files), and
  `project.newFiles` no longer lists them, so that closing the project can't delete them (#3294). The archive is a
  DAWproject file rather than the reference's XML, as the project format is DAWproject. Routing to tracks that weren't
  exported doesn't go along. Tracks inside an exported folder that can't be exported yet (VCA tracks) stay behind,
  and the result lists them as `skipped`; listed themselves, they are refused. The UI's notice after the export names
  the tracks left out and the media files that are missing from the table (`notices.exportTracksLeftOut`, a form for a
  single track and one for several, and `notices.missingMediaFiles`, [localization.md](localization.md)).
- **Child destinations** ([routing.md](routing.md)). Group/effect children follow copied parents through presets and
  archives, with new ids and the same formats, mappings, names and clamped volumes. Outputs, sends and recording inputs
  inside the copy use the copied children. Exporting a subset leaves out children of unexported channels. A route to an
  existing parent's child matches the parent track first, then the child's name, format and mapping; a same-named child
  under another parent is never used. Replacing a parent preserves its existing children under the replacement channel,
  refusing the import if its format cannot fit them. Children matching by name, format and mapping merge into the
  existing child, keeping its id and settings; imported inputs, outputs and sends use that child. Only the replacement's
  incoming children are merged: existing children stay distinct even when their names, formats and mappings coincide.
  Loading a preset's sound onto existing tracks keeps its existing routing policy. `tests/trackpresets_tests.cpp` checks
  preset/archive round trips, undo/redo, subset export, qualified matches, replacement without incoming duplicates,
  preserving identical existing children and their levels, remapped recording inputs, outputs and sends, and refusal of
  incompatible mappings.
- **Recording feedback.** Importing tracks or adding tracks from a preset refuses the entire edit if remapped recording
  inputs would create a routing loop, leaving the project unchanged. Validation runs after all copied channels are
  connected and again after import destinations replace or merge existing tracks. `tests/trackpresets_tests.cpp` checks
  feedback through same-named channels, child destinations and output busses, feedback introduced only by replacement,
  and that the unchanged project still saves and loads without feedback.
- **The tracks of a file.** `track.importSources` `{path, range, events}` lists the tracks of an archive or a project
  file, with their ids in the file, names, types, folders, whether they can be imported (`importable`), and the sample
  rates of the media files their events play (`mediaSampleRates`, each once, from the lowest, the events of the versions
  that aren't active too, and a sampler's sample and a drum machine's pads' samples, which come with the instrument),
  for choosing what to import and telling whether Convert Sample Rate has anything to convert for the tracks chosen; a
  media file nothing plays is nobody's. With `range`, as `track.import` takes it, only the events that the import brings
  with it count: the engine brings the file to the project's sample rate and leaves out what starts outside the range,
  as the import does, so that the two never disagree; a sampler's samples count wherever the range is. With `events`
  false, as `track.import` without events (default true), no events or track versions count, only the samplers' and drum
  machines' samples, which come with the instrument either way. And the file's name, sample rate, frame rate and start
  time, for comparing them with the project's (Project Settings, p. 205). Listing extracts no media files, nor does
  `track.presets`: the engine reads the file without them, and doesn't read a file in their place either, as the path of
  an embedded file that isn't extracted is its entry's name in the file, which would resolve against the working folder.
- **Importing tracks** (pp. 200-205). `track.import` `{path, tracks, track, events, settings, automation, destinations,
  existing, position, range}` copies tracks of an archive or project file into the project, in one undo step: `tracks`
  (default: every top-level track it can import), a listed folder with the tracks inside it, in the file's order, below
  `track` in its folder or at the bottom (Import Position for New Tracks); marker tracks go to the top level, and the
  project's marker track limit holds for new ones. Tracks that can't be imported yet stay behind, inside a folder or,
  without `tracks`, at the top level, and the result lists them as `skipped`, from top to bottom in the file; listed
  themselves, also inside a listed folder, they are refused. `events` brings events, parts, patterns, markers and track
  versions, `settings` the channel settings and inserts, `automation` the automation; all default to true. Without
  `settings` the channels start from the defaults, keeping their format, routing and instrument. Mute, solo, listen,
  monitor and record enable are off, and automation lanes read, as a new lane does: the reference doesn't import these
  states (p. 200). Routing between imported tracks stays; sends and outputs to other channels go to the tracks the
  project had before the import with the same name and type (not to other copies, which could route them in a loop),
  outputs to busses to its busses with the same name, or else the main output (p. 200). Clips come with the events, in
  the pool's top folder, unless the project has the same clip already (the same media file, name, fades, regions,
  hitpoints and warp), as after importing the file before: then the tracks share it, and two clips of the file that are
  the same become one (#1567). Media files the project has already, at the same path or with the same audio, are shared;
  drum maps the project has with the same name and sounds too. Media files embedded in the file are extracted next to
  it, into `<name> media` named as the file's versions are (`Mix v2.1 media` for `Mix v2.1`, #798), as `project.load`
  does: a file that is there with the entry's content stays as it is, write time included, and so does one with other
  content, the entry going beside it under a numbered name. The result lists the media files the import added as
  `media`.
  Linear positions from a file at another sample rate are rescaled to keep their time, as `project.set` does; faders,
  send and cue send levels and volume and send level automation above the project's fader top come down to it, from
  presets too. When what is
  imported ends after the project's end (its length in the project setup), the end moves to where it ends, up to the
  setup's 24 hours (the note on Import Position, p. 204): its events, parts, markers (a cycle marker's end too) and
  automation points, not those of versions that aren't active.
- **Onto existing tracks** (Destination Track, pp. 200, 203). `destinations` `[{source, track}]` imports listed tracks
  onto the project's tracks of their type instead of as new ones. A group, effect, folder, marker or ruler track
  replaces the track, a folder with the tracks inside it: the copy takes its place, among the new tracks the result
  lists, and what played or sent into the track's channel goes into the copy's. A marker track replaced makes room for
  its copy, so a project with the most marker tracks (10) can still take a marker track's data that way (p. 201), and
  the copy of the active marker track is the active one. A track inside a replaced one can't be a destination too, in
  either order: the refusal names both tracks. New tracks below a track inside it go below the copy instead, in the
  folder around it. An audio, instrument or MIDI track gives the track what it brings, and the track keeps its id, name
  and buttons: with `events` its events and parts as `existing` says (On Import on Existing Tracks: `replace` removes
  the track's first, `add` adds them, `version`, the default, puts them into a new version of the track, as the
  manual's note on Events and Parts says; the tracks imported onto get their new versions together), and its other
  versions after the track's, versions that share an ID in the file sharing a new one in the project, and a version
  named as one of the track's getting the next free `vN` name (a source with only its first version, with `replace`
  or `add`, leaves the track storing no version of its own, #1629); with `settings` its channel settings (the delay not
  onto a track where a freeze locks it), inserts, routing and drum and articulation maps, the track's plugins going with
  their automation; with `automation` its automation in place of the track's, and without it, once events or settings
  are imported onto the track, the track loses its automation (the note on Automation, p. 204). The IDs of the file's
  versions become new ones, one for each ID of the file, on the new tracks too, including the implicit first version of
  a track without a version list, so that none of them falls into a version group the project has of its own; the new
  version of a track imported onto gets the ID its source's active version has, so that the tracks imported onto get one
  ID when the versions their sources played shared one in the file, and the versions that shared one there keep playing
  together here when they didn't (p. 233). What played or sent into the copy's channel, such as another imported track,
  goes into the track's. Its events, parts, versions and automation take the track's time base. A source goes onto one
  track, and not one inside a listed folder, which brings it along.
- **Where the events go** (Import Position, p. 204). `position` `absolute` (the default) puts them at the timecode
  they had in the file, so they move by the difference of the project start times (project setup's start); `relative`
  keeps them as far from the project start as from the file's; `cursor` puts them as far from the project cursor. That
  moves linear positions by samples and musical positions by the same time in the project's tempo. An import that
  would put events before the project start is refused. `range` `{start, end}` (Range) imports only the events,
  parts, markers and automation points that start from `start` up to `end`, an audio event in a part with its part.
  `start` and `end` are samples from the file's start at the project's sample rate, as a file at another rate is
  converted to the project's first.
- **Media files** (Media Files, p. 205): `media.prepareArchive` `{media}` copies the media files given into the
  project's media folder, and `media.conform` `{media}` converts them to the project's sample rate, both as jobs with
  undo steps of their own, as for the pool; the dialog sends them with the import's `media`.
- Tempo, signature, arranger, transpose and chord tracks, which a project has one of, and VCA tracks with their link
  groups can't be exported or imported yet.
- `track.duplicate` copies tracks with code of its own (`copyTrack` in `projectmodel.cpp`) rather than the copier
  of `track.import`: a duplicate keeps what an import leaves out (buttons, routing to the same channels, shared MIDI
  parts, clips, freeze files, chord track following, VCA tracks), and copies within one project.

## UI

| Item | Command | Where | What it does |
|---|---|---|---|
| Tracks from Project or Track Archive... | `file.importTracks` | File > Import | the OS's open dialog, then the Import Options dialog (below) for the file |
| Selected Tracks... | `file.exportTracks` | File > Export | the OS's save dialog (`.dawproject` added to a name without an extension), then `track.export` of the selected tracks, copying the media; disabled without a selection; the engine's refusal shows in the project error dialog, the tracks it left out and the media files missing in the same dialog titled Export Selected Tracks (`ProjectFiles::showNotice`) |
| Add Track from Preset... | `project.addTrackFromPreset` | track list's context menu | the track preset dialog: `track.addFromPreset` below the first selected track |
| Save Track Preset... | `track.saveTrackPreset` | track list's context menu | the track preset dialog: `track.savePreset` of the selected tracks; disabled without a selection |
| Load Track Preset... | `track.loadTrackPreset` | track list's context menu | the track preset dialog: `track.loadPreset` onto the selected tracks; disabled without a selection |

The Import Options dialog (`resources/ui/track-import.rml`, pp. 202-205) gets the file and the first selected track from
`app::AppUi` and lists the file's tracks with `track.importSources` as a tree: each with a checkbox for importing it (on
for every track that can be imported), its name and type, and its destination, New Track or a track of the project of
its type. The tracks inside a folder that is imported go along with it, so their own choices are disabled; with the
folder off, they are imported on their own. Tracks that can't be imported yet show, disabled, marked as such, so the
tracks an import leaves out are known before it. Above the list are Select All, Deselect All, Expand All, Collapse All
(the folders fold), Select Matching (each imported track's destination becomes the project's first track of the same
name and type, unless another imported track has it or a folder around it, which replaces the tracks inside it: the
outermost tracks go first, so that the import isn't refused; tracks that go along with their folder keep New Track),
Reset (New Track for each) and the search field with Clear Search, which shows only the tracks whose names contain the
text. Below it are the options of `track.import`: Events and Parts, On Import on Existing Tracks (disabled without
events), Import Position, Range with its start and end as timecodes of the file and Use Locators (the timecodes of the
left and right locators, which is where Absolute Position puts what has them in the file), Channel and Inspector
Settings, Automation and Import Position for New Tracks (Bottom of Track List without a selected track). The range
fields are timecodes at the project's frame rate, which the dialog turns into `range` as samples at the project's sample
rate from the file's start. Project Settings shows the file's and the project's file name, sample rate, frame rate and
start. Copy to Active Project Folder (disabled while the project has no project folder: neither a file nor a folder it
was made in) sends `media.prepareArchive` for the media
files the import added, and Convert Sample Rate (only with it, and only while one of the tracks imported, checked or
going along with a checked folder, has a media file at another sample rate than the project's in what the import
brings, whatever the file's own rate: the dialog unions those tracks' `mediaSampleRates`, p. 205, listed again for the
range while Range is on and its fields are two timecodes and without events while Events and Parts is off, once for
each range and choice of events) `media.conform` for those at another sample rate, through `gnubase.ui.command` so that
the pool shows how they go. A range field counts once it is left (Enter is OK), not for each key typed into it,
as each new range has the engine read the file again. The engine's refusal shows in the dialog, which stays open.

```
#track-import-dialog
  #import-select-all, #import-deselect-all, #import-expand-all, #import-collapse-all
  #import-select-matching, #import-reset, #import-search, #import-clear-search
  #import-tracks             .import-track rows: #import-fold-<id> (folders), #import-source-<id>,
                             #import-destination-<id>; #import-children-<id> holds a folder's tracks
  #import-events, #import-existing, #import-position, #import-range, #import-range-start, #import-range-end,
  #import-locators, #import-settings, #import-automation, #import-new-position
  #import-source-settings, #import-active-settings
  #import-copy, #import-convert
  #import-message            the engine's message when it refuses
  #import-confirm            OK
```

The track preset dialog (`resources/ui/track-preset.rml`) gets the mode and the selected tracks from `app::AppUi` and
does the rest in its Lua through the engine's commands: a name field for Save, with MIDI tracks among the selected ones
a choice of what they keep, Channel and Patch, Channel or Patch (`keep`), a list of the presets for Add, and for Load
only the presets whose track types are those of the selected tracks in their order, a preset that keeps only one of a
MIDI track's channel and patch named with it ("Keys (Patch only)"). In Load and Add modes the dialog also offers Rename
Preset, which edits the selected preset's name in place with OK and Cancel, and Remove, which deletes it; both refresh
the list. When the engine refuses, its message shows and the dialog stays open.

```
#track-preset-dialog
  #preset-title     Save Track Preset, Load Track Preset or Add Track from Preset
  #preset-row       #preset-name (Save) or #preset-list (Load, Add)
  #preset-manage-row  #preset-rename, #preset-remove (Load, Add)
  #preset-rename-row  #preset-rename-name, #preset-rename-ok, #preset-rename-cancel
  #preset-keep-row  #preset-keep (Save with MIDI tracks): "", channel or patch
  #preset-message   the engine's message when it refuses
  #preset-confirm   OK
```

## Not yet

Of the Import Options dialog: Range cuts nothing, so events and parts that start in it come whole, and musical positions
move by the same time rather than by bars and beats when Bars+Beats is the primary time format (p. 204); tracks inside
an imported folder are all imported or none; the media files are copied and converted after the import, as undo steps of
their own. Importing chord, signature and tempo tracks, VCA tracks and link groups; the Export Selected Tracks dialog
with Reference Media Files (the engine's `copyMedia` false); routing of exported tracks to tracks that weren't exported;
frozen tracks keep their freeze file only in their own project, so they import unfrozen; shared copies of MIDI parts
import as parts of their own. Presets: the media browser with attributes, previews, the type subfolders, factory
presets, instrument plugin presets and extracting the sound of an instrument (p. 241), loading only the inserts or the
equalizer of a preset (p. 243), drum maps and Input Transformer settings in presets, pattern banks, and the inspector's
Load Track Preset button. The [media rack](media-rack.md) drags presets onto tracks.

## Checks

- `tests/trackpresets_tests.cpp`: `track.savePreset` and `track.loadPreset` give tracks of the preset's types its sound
  in one undo step, not the buttons or the routing, and refuse other types, counts and orders, unknown presets, folders
  and bad names; multi-track presets; modulators come with the preset, with their connections, trigger tracks and
  side-chain sources remapped (`tests/modulators_tests.cpp`); a MIDI track's preset keeping its channel or its patch
  alone, which loading it leaves as the track has it and new tracks from it get at the default, and another `keep`
  refused; `track.presets`
  lists names and types, and what a preset keeps; `track.addFromPreset` adds below a track or
  at the bottom; `track.export` and `track.import` round-trip a folder with its group channel, an audio track with its
  event, media file, insert, send and automation, a MIDI track playing an instrument track and an effect track, in one
  undo step, and import some tracks only, without events, settings or automation, with sends that find the project's
  track of the same name; `track.import` from a project file below a track, with marker tracks at the top level;
  automation reads after an import; listing a file's tracks extracts no media and reads no file of an entry's name in
  the working folder; `track.importSources` tells which tracks can be imported and the file's project settings; folders
  go along without the VCA tracks inside them, which `skipped` lists from top to bottom, and listed inside a listed
  folder they are refused; routing by name finds only the tracks the project had; importing onto existing tracks
  replaces an effect track and a folder in their places, with sends going to the imported effect track, refuses a
  destination inside a replaced folder, naming both tracks, and puts new tracks below a track inside it below the copy,
  also in a folder around it, and gives an instrument track the settings and a new version with the part (or replaces or
  adds to its parts), keeping its buttons, in one undo step, and refuses tracks of another type and sources that aren't
  imported; a marker track replaces one of a project with 10, as the active one; merged versions keep the IDs they
  shared and get names of their own, the new versions of the tracks imported onto getting the ID their sources' active
  versions share, also when the sources don't play the versions they share, and the versions of new tracks getting IDs
  of their own, which they share with a track imported onto and a saved project keeps, a new track's only version not
  counting as track versions for the project rules; without automation, importing
  events or settings onto a track resets its automation, while importing neither leaves it and records no undo step;
  musical tracks merge onto linear ones with their versions and automation; Absolute, Relative and Cursor Position and
  Range, in samples at the project's rate, place the parts, and events before the project start are refused; the
  project's end moves after what is imported, also after an audio event's end at the project's rate, an empty audio
  part and an automation point, up to 24 hours; `track.importSources` lists, for each track, the sample rates of the
  media files its events play, each once from the lowest, also those of the versions that aren't active, of a
  sampler's sample and of a drum machine's pads' samples, and not one of a media file nothing plays, with a range only
  those of the events that start in it, at the project's rate, while the instruments' samples stay, and without events
  only the instruments' samples, with a range or without; it refuses a range that doesn't end after its start.
  `tests/backup_tests.cpp`: `media.prepareArchive` with `media` copies only those.
  `tests/mixer_tests.cpp`: a lower fader top brings volume automation down, and the project saved then opens with
  GNUbase's own data. In the app: File > Export > Selected Tracks and File > Import > Tracks through the file dialogs
  and the Import Options dialog, which imports below the selected track, imports onto the track of the same name with
  Select Matching, shows the engine's refusal and the tracks that can't be imported, shows the file's and the project's
  settings, folds and searches the tracks, leaves a track inside a matched folder at New Track, keeps the upper of two
  file tracks of one name on the project's track and leaves a track that goes along with its folder at New Track,
  resets the destinations, offers Convert Sample Rate for a checked track's media files at another rate, and takes it
  back when that track goes and when no media file of the file is at another rate than the project's, counts a track
  that goes along with a checked folder though its own box isn't checked, takes it back without Events and Parts and
  for a range that leaves the media file out, once the range field is left rather than while it is typed, and offers it
  again with Use Locators, and imports a range from the locators' timecodes at Relative Position; the engine's refusals
  of an export in the project error dialog and the tracks it left out in the dialog titled Export Selected Tracks; and
  the track preset dialog's Save, with a MIDI track's patch alone and no choice for an audio track, Load (with only
  matching presets listed, the one that keeps the patch alone named so) and Add; `track.renamePreset` and
  `track.removePreset` change the preset library without touching the project or its undo history, and the dialog
  renames and removes presets and shows a refusal.
