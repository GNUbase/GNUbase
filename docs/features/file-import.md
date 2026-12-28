# File import

Audio and MIDI files are imported into the project window (#92, reference manual pp. 357-366) with File > Import, or
by dropping them from the OS's file manager onto the event display.

## Audio files

`audioFile.import` (`src/engine/document/audiofilecommands.cpp`) imports audio files in every format the engine reads:
WAV (also RF64 and Wave64), AIFF, FLAC, Ogg Vorbis, MP3 and AAC in M4A, MP4 and ADTS files
([aac-import.md](aac-import.md), #1872). The audio of video files and REX loops are below. Each file becomes a media
file, a clip named after it and an audio event at `position` (sample frames from the project start, rebased to the
track's time base), each on an audio track of its own: the first on `track` if given, the others on new audio tracks
named after them with their channel format (stereo beyond 8 channels), all at `position`. With `oneTrack` the files go
one after another on one track: `track`, or a new one. Files that are split (below) aren't placed by either: `track`
takes the first file that isn't. A file the media library tags as drums or effects makes an event that starts with
Global Transpose Independent (p. 421, [transpose.md](transpose.md)). Before #480, `track` alone put every file on that
track; `oneTrack` with `track` does that now. The command's result is the job (version 3, since #611), whose result has
the tracks, media files and events.

MP3, Ogg Vorbis and AAC files are always converted, whatever the options say (reference manual p. 360): each is written
as a 32-bit float WAV file at its own sample rate into the media folder, and the media file, clip and event use the WAV
file, while the clip and track keep the name of the file imported. FLAC files stay as they are. A project without a file
that wasn't made in a project folder ([project-files.md](project-files.md)) has no media folder yet, so its MP3, Ogg Vorbis and AAC files go where its recordings go: `Recordings` in the settings
folder, or the temporary folder without one (`unsavedMediaFolder` in `src/engine/media/backup.h`,
[recording.md](recording.md)), and are referenced from there; without either folder the import refuses them. Saving the
project copies them into its media folder, as it does its recordings, so that they end up in the project's `Audio`
folder (reference manual p. 360): `project.save` starts the job `media.prepareArchive` uses for the media files in that
folder and returns it, and once the copies are done the media are pointed at them as an undo step of its own, which the
next save keeps (#611). They stay in `Recordings` when the project is closed without saving, as recordings do. That
keeps one place and one rule for the files an unsaved project makes. Converting only once the project is saved would
play the compressed file until then and make saving a long conversion; a temporary folder of their own would be a second
such place, with recordings left out.

Surround Ogg Vorbis and AAC files come in the order of the [channel formats](channel-formats.md), which is WAVE's: a 5.1
file is L R C LFE Ls Rs, though it is stored as L C R Ls Rs LFE in Ogg Vorbis ([Vorbis I, section
4.3.9](https://www.xiph.org/vorbis/doc/Vorbis_I_spec.html)) and mostly as C L R Ls Rs LFE in AAC (the channel
configurations of ISO/IEC 14496-3; [aac-import.md](aac-import.md) has the others). `AudioFileReader` reorders them
(#3117, `src/engine/audiofile/channelorder.h`), so everything that reads a file gets the same order: the import and its
split files, playback of a file used where it is, waveforms, previews and statistics. Channels keep the order of the
file if one has no known speaker or two have the same, or if there are more than eight. The 6.1 layout of Ogg Vorbis
becomes WAVE's, L R C LFE Cs Sl Sr, for which there is no channel format. WAV files converted by an import before #3117
keep the codec's order: import the file again. So do the WAV files that offline processing, sample editor edits and the
like made before #3117 of an Ogg Vorbis or AAC file used where it is, until they are rendered again. The other formats'
channels, such as those of an AIFF file with a layout of its own, come as they are stored.

The options of the reference's Import Options dialog:

- **copy** copies files from outside the project folder into its media folder (`Audio` next to the project file) as one
  job, the one `media.prepareArchive` and `media.add` with copy use (`startMediaCopy` in `src/engine/media/backup.h`):
  the import adds the files where they are, and when the copy is done the media are pointed at the copies as an undo
  step of their own.
- **convert** writes files at another sample rate than the project's into the media folder as 32-bit float WAV files
  at the project's sample rate (`convertSampleRate` in `resampler.h`), the format `media.convert` writes; MP3 and Ogg
  Vorbis files then go to the project's sample rate as well. There is no project bit depth to convert to yet.
- **splitChannels** writes each channel of a file with several channels into the media folder as a mono WAV file named
  after the file and its speaker (numbers beyond 8 channels), each on a new mono track at `position`. **nameFormat**
  (the dialog's Name Format, #477) says what goes between the two, for other applications that expect their own
  names: `dash` (`take-L.wav`, `take-R.wav`, the default), `underscore` (`take_L.wav`), `dot` (`take.L.wav`) or
  `space` (`take L.wav`). It converts in the same pass when both are on. Mono files aren't split and go where `track`
  and `oneTrack` say.

With **clipsOnly** the files only go into the pool, as clips without tracks or events (the pool's Import Medium,
[pool.md](pool.md)). `copy`, `convert` and `splitChannels` need a project folder. Reads, conversions and splits run as a
job, off the command thread, as `media.convert` does, and the command returns the job at once; `job.progress` says which
file it works on and `job.cancel` stops it. Once the job finishes, the import is one undo step ("Import audio files")
made of the `media.add`, `clip.add`, `track.add` and `audioEvent.add` a client would send, so it emits their events. A
cancelled or failed job changes nothing and removes the files it wrote. Undo leaves written files on disk, as for
`media.convert`, whose job removes only files it created and refuses a path a running conversion writes.

## Audio from video files

`AudioFileReader` also reads the audio of video files (#479, reference manual pp. 363, 1541-1542), in the reference's
containers: MOV, MP4 and AVI. It finds the first audio track and reads AAC ([aac-import.md](aac-import.md)), PCM (8 to
32 bits, 32 and 64-bit float, both byte orders) and MP3. `aacreader.cpp` parses MOV and MP4 files, old MOV files without
a file type box too, and `moviereader.cpp` AVI files, also longer ones of several RIFF lists and recordings that were
cut off. Both give the places of the audio between the pictures, which `moviereader.cpp` reads. The audio of MOV and MP4
files starts and ends where their edit list says, so it stays in time with the picture and has none of an MP3 encoder's
priming. Other codecs are refused by name.

`AudioFileInfo::movie` marks PCM and MP3 from a video file, so that an import always writes the audio into a WAV file in
the media folder, as it does AAC. The video itself is not imported yet ([video.md](video.md#not-yet)).

- **File > Import > Audio from Video File...** (`file.importVideoAudio`) imports onto the selected track at the project
  cursor, as Audio File does, with the Import Options dialog or its settings.
- **Media > Extract Audio from Video File...** (`pool.extractAudio`) puts the audio into the pool only.

## REX loops

`audioFile.import` reads REX2 (`.rx2`) files, recognized by content, and the older `.rex` and `.rcy` files, by name
(#479, reference manual pp. 363-364). `rexfile.cpp` decodes them with VelociLoops ([third-party.md](../third-party.md)).
The slices go one after another into a 32-bit float WAV file at the loop's sample rate in the media folder, and instead
of an audio event the track gets an audio part ([audio-parts.md](audio-parts.md)) named after the file, as long as the
loop, with an event for each slice at its place in the bar. So the loop plays at the project's tempo from the start, and
on a track with musical time base follows later tempo changes. A slice's event is as long as the slice with the tail
that the file asks for to fill the gaps at slower tempos; a muted slice's event is muted. `convert` and `splitChannels`
don't apply, as the events play the slices' places in the file; `clipsOnly` adds the WAV file's clip without the slices.

## MIDI files

`midiFile.import` imports standard MIDI files of type 0, 1 and 2, with tempo and markers
([midi-files.md](midi-files.md)). The options of the reference's MIDI file import (reference manual pp. 364-365, #478)
are its parameters:

- **position** (sample frames from the project start, as for `audioFile.import`; default 0) is where the file starts.
  The project's tempo and time signatures before it stay; a tempo ramp through the position ramps on up to the tick
  before it, so that nothing before the position moves. From there on the file's replace them unless `tempo` is
  false, starting at 120 BPM in 4/4 unless the file sets its own, and a time signature moves to the next bar start,
  as every one does. After the file's end (the end of its last track) the project's tempo is the project's again
  if it changes after the position or the project has content that ends after the file's end: parts and audio
  events (also on the tracks' other versions), markers and arranger events by their end, and chord, scale and
  transpose events and automation points, which hold from their position on, by their position, so one right at the
  file's end counts. Content on linear tracks keeps its time in samples, so it counts by where the file ends in the
  file's tempo. An audio event on a musical track keeps its start in ticks and its length in samples, so it counts by
  its start in the file's tempo plus its length, wherever it starts; one whose clip plays in musical mode stretches
  with the tempo and counts by its end in ticks in the project's tempo before the import. On a linear track an audio
  event whose clip plays in musical mode keeps its start in samples and its length in beats, so it counts by its
  start in ticks in the file's tempo plus that length. The project's tempo then goes on from the tempo it had at the
  end, with its later changes; the same goes for its signatures, from the next bar start. Otherwise, in a new
  project for instance, the file's last tempo and signature go on: there is nothing of the project's to keep, and the
  file's tempo then holds for what follows it, as when the project is made from the file. Without `tempo` the file
  plays in the project's tempo from the position.
- **dissolve** false keeps a type 0 file in one track with all its MIDI channels (Auto Dissolve Format 0 off).
- **singlePart** puts the whole file into one part on one track (Import Dropped File as Single Part): **track**, a
  MIDI or instrument track of the project, or a new track named after the file. On a linear track of the project
  the part's start and length are in samples at the project's tempo, as on every linear track; its notes stay in ticks.
- Each new MIDI track plays its settings on its file track's MIDI channel: its `midiChannel` (`channel.set`,
  [mixer.md](mixer.md)) is the channel of the file track's notes and channel events if they all have the same, else
  Any (a track of several channels, or a single part of several). A MIDI track of the project that `track` names
  keeps its own.
- **extractPatch** and **extractVolumePan** (Extract First Patch, Extract First Volume/Pan) make each MIDI track's first
  program change, with its bank, and its first MIDI volume (CC 7) and pan (CC 10) the track's `program`, `bank`,
  `midiVolume` and `midiPan` (`channel.set`) instead of events in its part. Only those on the MIDI channel the track's
  settings go out on (channel 1 for Any), so an event of another channel stays in the part, where it plays on its own
  channel on a track set to Any and on the track's channel otherwise ([mixer.md](mixer.md)). Instrument tracks have no
  such settings, so their events stay. A track that has nothing left after that keeps its settings but gets no part.
- **automation** (Import Controller as Automation Tracks) moves the continuous controllers into automation lanes of
  their tracks with `midi.extractAutomation` ([midi-functions.md](midi-functions.md)), after the extraction above.
- `trackType` (Destination: MIDI or instrument tracks) and `markers` (Import Markers) were there before.

All of it is the one undo step of the import.

## In the project window

- **File > Import > Audio File...** (`file.importAudio`) opens the OS's file dialog for audio files, several at once,
  and **MIDI File...** (`file.importMidi`) for a MIDI file (`app::AppUi`). The audio files the user chooses go to
  `ui::EventDisplay::importToSelection` (`src/ui/fileimport.cpp`), at the project cursor, with the track list's
  selection (#480). MIDI File... asks first whether to create a new project, and the file goes to
  `ui::EventDisplay::importMidi`, at the project start or the left locator ([MIDI file import](#midi-file-import)).
- **Refused imports** say why: when the engine refuses `audioFile.import` or `midiFile.import` from the project window,
  such as for a file that can't be read or, with the signature or tempo track locked, a MIDI file in another time
  signature or tempo, the event display tells the app (`EventDisplay::onImportFailed`), which shows the error in the
  dialog the project file commands use (`project-error.rml`, [project-files.md](project-files.md)); without the app it
  is logged. So do File > Import > Tempo Track and Markers and their exports ([tempo-track.md](tempo-track.md)) (#1976).
- **The selected track** (reference manual p. 360): audio files go onto the selected track, and onto new tracks only
  when no track is selected. The manual describes one file and one selected track; for the other cases GNUbase
  follows the pool's Insert into Project (pp. 745-746), which inserts clips onto one track or each onto a different
  track:
  - With several tracks selected, the first of them, top to bottom, takes the files (p. 746). An audio track inside a
    folded folder stays selected and takes them too.
  - With several files, the selected track takes the first one and the others go onto new tracks, all at the project
    cursor; with Import Files on One Track (p. 358) they all go onto the selected track, one after another. That
    several files go onto several tracks unless the option is on is GNUbase's reading of the option, not something
    the manual says.
  - A selected track that isn't an audio track (MIDI, instrument, folder, group, effect) takes no audio: the files go
    onto new tracks, as without a selected track (p. 746: the clip goes onto the selected track "or on a new audio
    track").
  - Split Channels puts every channel of a file with several onto a new mono track of its own (p. 358), whatever is
    selected; mono files still go onto the selected track.
  - New tracks go to the end of the project: imports keep adding their tracks at the end, unlike Add Track, whose
    tracks go below the selection ([add-track.md](add-track.md)).
- **Drag and drop**: files dropped on the event display (the shell's `filedrop` event) go to the track of the lane under
  the mouse if it is an audio track, on a take lane of a track whose lanes show on that lane ([comping.md](comping.md)),
  else to new tracks, at the time under the mouse. Dropped outside the lanes, such as on the track list, they go to the
  project cursor, and MIDI files there are a drop too (the manual's drop "into the Project window", p. 365): they take
  the drop's settings below, at the project cursor, not File > Import's project start or left locator. On a track's row
  in the track list they go on that track as on its lane, beside the lanes of a track whose lanes show on the lane at
  the mouse's height; elsewhere, such as below the rows, on a folder's row, on an automation track's row or on the row
  of a track that doesn't take them (an audio file on a MIDI track's row, a MIDI file on an audio track's row or,
  without Import Dropped File as Single Part, on a MIDI track's row), onto new tracks. Agents and UI tests drop files
  with `ui_drop` (`ui::Automation::drop`).
- MIDI files (`.mid`, `.midi`, `.smf`, and `.midiloop` from the media rack) are imported at once, with the MIDI import
  preferences below, where they are dropped; with Import Dropped File as Single Part into one part, on the MIDI or
  instrument track of the lane under the mouse or of the track list row, or on a new track elsewhere. Audio files open
  the **Import Options** dialog (`resources/ui/import-options.rml`): Copy Files to Project Folder, Convert to Project
  Sample Rate, Split Channels and Import Files on One Track. The first three are disabled while the project has no media
  folder (`project.location`), the last for a single file and for files dropped on a track, which all go on it. Split
  Channels has the Name Format pop-up (`nameFormat`), disabled with it. OK sends `audioFile.import`. The dialog takes
  its title, labels, drop-down choices and buttons from the string table (`importOptions.*` and `common.*`,
  [localization.md](localization.md)).

## Import preferences

The user settings of the Editing > Audio preferences (reference manual pp. 357-359, #477) decide whether the dialog
opens:

- `editing.onImportAudio`: `openOptionsDialog` (the default) opens the Import Options dialog for every audio import
  in the project window, by File > Import > Audio File, by dropping files and by the pool's Import Medium;
  `useSettings` imports at once with the options in the settings below.
- `editing.importAudioCopy`, `editing.importAudioConvert`, `editing.importAudioSplitChannels`,
  `editing.importAudioNameFormat` and `editing.importAudioOneTrack`: the options. Copy, Convert and Split Channels
  apply once the project has a file, as in the dialog, and Import Files on One Track where the dialog would offer it.
  The manual's preferences have no Import Files on One Track; GNUbase keeps it with the others, so that Do not ask
  again (below) doesn't drop that choice.
- The dialog starts from these settings, and OK keeps the options it could choose in them (the disabled ones stay as
  they were). The dialog and Use Settings so share one set of options, which also survives a restart; before #477 the
  dialog only remembered its choices while GNUbase ran.
- **Do not ask again** in the dialog sets `editing.onImportAudio` to `useSettings` after keeping the dialog's
  choices, so the next imports run without it. `settings.set` or `settings.reset` of `editing.onImportAudio` brings
  it back, as does Open Options Dialog on the preferences' Editing > Audio page (below).
- The preferences dialog's **Editing > Audio** page ([preferences.md](preferences.md)) shows On Import Audio Files
  and, under On Import Audio Files Settings (p. 359), Copy Files to Project Folder, Convert to Project Sample Rate,
  Split Channels and Name Format, labelled and listed as in the Import Options dialog. Import Files on One Track
  isn't there, as it isn't among the manual's preferences; the dialog alone changes it.

The event display reads the settings with `settings.list` for each import, so a change through MCP or Lua applies to
the next import.

## MIDI file import

- **File > Import > MIDI File...** (`file.importMidi`) asks first whether to create a new project for the file
  (`resources/ui/import-midi.rml`, reference manual p. 365): Yes and No open the OS's file dialog
  (`gnubase.ui.importMidi` with `newProject`, `app::AppUi::chooseMidiImport`); Cancel imports nothing. Yes then
  starts a new empty project, after the unsaved changes question if the project has changes
  (`ui::ProjectFiles::newProject`, [project-files.md](project-files.md)), and imports the file into it with its
  tempo; No imports it into the open project. The file goes to the project start, or with Import to Left Locator to
  the left locator, and onto new tracks: the selected track takes no MIDI file.
- **The MIDI import preferences** (MIDI > MIDI File, reference manual pp. 1611-1612) are user settings that the
  event display reads with `settings.list` for every MIDI import, menu or drop: `midi.importExtractPatch` and
  `midi.importExtractVolumePan` (on by default), `midi.importAutomation`, `midi.importToLeftLocator` (File > Import
  only: a dropped file goes where it is dropped), `midi.importMarkers` (on), `midi.importSinglePart` (dropped files
  only, as the manual says), `midi.importIgnoreTempo` (Ignore Master Track Events on Merge: into the open project
  only, as a new project always takes the file's tempo), `midi.importDissolveFormat0` (on) and
  `midi.importDestination` (`midi` or `instrument`). The manual doesn't say which are on by default; GNUbase's
  defaults keep everything the file holds and its tempo. The preferences dialog shows them on its MIDI > MIDI File
  page ([preferences.md](preferences.md)).

## MIDI file export

- **File > Export > MIDI File...** (`file.exportMidi`, reference manual pp. 207-208, #2765) opens the OS's save
  dialog with a MIDI file filter (`mid;midi;smf`) and adds `.mid` when the chosen name has no extension. It then shows
  the MIDI Export Options dialog (`resources/ui/midi-export-options.rml`), whose options start from the user settings
  `midi.export*`; OK sends `midiFile.export` for all MIDI and instrument tracks (the engine's default) with the chosen
  path and the options: type 0 or 1 (`type`), resolution (`ppq`), the locators as `range` when Export Locator Range is
  on, Export Markers (`markers`), Export Inspector Patch (`inspectorPatch`), Export Inspector Volume/Pan
  (`inspectorVolumePan`), Export Automation (`automation`), Export Inserts (`inserts`), Export Sends (`sends`) and
  Export includes Delay (`delay`, #3101). A refused or failed export shows in the project error dialog
  ([project-files.md](project-files.md)).
- **The MIDI export preferences** (MIDI > MIDI File, reference manual pp. 1611-1612) are the same options on that page
  ([preferences.md](preferences.md)): Export Inspector Patch (`midi.exportInspectorPatch`), Export Inspector Volume/Pan
  (`midi.exportInspectorVolumePan`), Export Automation (`midi.exportAutomation`), Export Inserts (`midi.exportInserts`),
  Export Sends (`midi.exportSends`), Export Markers (`midi.exportMarkers`), Export as Type 0 (`midi.exportType0`, off
  by default), Export Resolution (`midi.exportResolution`, 24 to 960 ppq, 480 by default), Export Locator Range
  (`midi.exportLocatorRange`, off by default) and Export includes Delay (`midi.exportDelay`). The first six and the
  last are on by default, so that the file plays as the project does; the manual doesn't say.

## Not yet

Of the MIDI file import options: Convert RPN/NRPN to Single Events, which needs RPN and NRPN events of their own (the
project holds them as the control changes they are made of, #177), Import Karaoke Lyrics as Text, which needs lyric and
text events (#719), and the Destination that loads a multi-timbral instrument per channel, which needs plugin
instruments. Audio CDs on macOS ([audio-cd-import.md](audio-cd-import.md)).

## Checks

`tests/audioimport_tests.cpp` imports files of every supported format (WAV, RF64, Wave64, AIFF, FLAC, Ogg Vorbis and
MP3) onto new tracks at a position and undoes it in one step, lays files out one after another with `oneTrack` and
`track`, converts MP3 and Ogg Vorbis files without `convert` to WAV files with the signal they decode to (into the media
folder, also with `copy` and `clipsOnly`, and in an unsaved project into `Recordings`, which the first save copies into
the media folder as an undo step of its own, and removed again when a later file fails, refused without a folder to
convert into, and which stay there when the unsaved project closes without saving), converts as a job that adds the
import as one undo step when it finishes and, cancelled partway through, removes its partial file and adds no undo step,
and leaves FLAC files as they are, converts a 44.1 kHz WAV file and an MP3 file into the media folder and leaves a 48
kHz file where it is, splits stereo and 5.1 files into mono files per speaker, splits and converts a 44.1 kHz stereo
file in one pass, which leaves only its two mono files in the media folder, names split files as each `nameFormat` says,
copies with one job, puts the first file on a given track and the others on new tracks (one undo step), places only the
files that aren't split with `track`, and rejects what it can't do, removing converted files when a later file fails.
`tests/movieaudio_tests.cpp` reads small MOV, MP4 and AVI files with PCM in several formats bit for bit, also after a
seek, and with MP3 and AAC, also trimmed by an edit list, refuses damaged files and other codecs, and imports them into
the media folder; `tests/audiocd_ui_tests.cpp` runs the two menu items for them. 5.1 Ogg Vorbis, M4A and ADTS files with
a level of its own on each speaker play each one on its speaker of a 5.1 bus, and split into files named after them (#3117).
`tests/rexfile_tests.cpp` reads the
sample files of the REX library and imports two loops one after another on a linear and a musical track at another tempo
than theirs: the parts' places and lengths and each slice's event, undone in one step; muted slices, a loop into the
pool only, and one that `convert` and `splitChannels` leave as it is.
`tests/fileimport_tests.cpp` drives the app's UI through the automation API: the File > Import items, the Import Options
dialog with its disabled options, Cancel and Import Files on One Track at the project cursor; File > Import > Audio File
with the file dialog answered as the user would, onto the selected musical audio track (the first file, all of them with
Import Files on One Track, the first of several selected tracks, one inside a folded folder), onto new tracks with no
track or a MIDI track first in the selection, and with Split Channels a stereo file onto new tracks and a mono file onto
the selected track, each one undo step; audio files dropped on an audio track's lane, one and two of them, and on its
row in the track list at the project cursor, on a take lane and on the track list row beside it, and MIDI files of type
0 and 1 dropped below the tracks. Its track list rows that don't take a drop get new tracks: a folder's, an automation
track's, a single-part MIDI file on an audio track's row, an audio file on a MIDI track's row and a MIDI file on a MIDI
track's row without Import Dropped File as Single Part; a single-part MIDI file on an instrument track's row goes on
that track. It also runs File > Export > MIDI File: the menu item, the save dialog and its `.mid` extension, the MIDI
Export Options dialog's settings, values, type 0 choice, locator range and the delay switched off and on, the exported
file, and a failed export's error dialog. `tests/trackdelay_tests.cpp` exports a track with a delay of either sign.
`tests/midifile_tests.cpp` exports the Inspector patch, MIDI volume and pan and automation lanes as controller events
and applies MIDI modifiers, inserts and sends when their options are on, and round-trips the written events through
`midiFile.import` and `midiFile.export`. `tests/midifileimport_tests.cpp` imports MIDI files with each option of
`midiFile.import`: at a position with and without tempo (the project's tempo before it, the file's after, its signature
at the next bar and its markers moved along; inside a tempo ramp, which plays on up to the position and after the file's
end; the project's later tempo and signature changes kept after the file's end, and its constant tempo and signature
kept after the file's end when a part follows it, or an audio event, an audio or MIDI part or a marker on a linear
track, a part on another version of its track, an arranger, chord or scale event, a transpose event on a linear
transpose track or an automation point on a linear track, a chord, a scale, a linear transpose event and a linear
automation point right at the file's end, a linear audio event that ends after it only in the file's tempo, audio events
and parts on another version of their track and an audio event on a musical track after a file slower than the project,
audio events on musical tracks that end after the file's end only in the file's tempo (one that starts in the file, one
that starts before it) and audio events in musical mode on linear tracks that end after it only in the file's tempo (one
that starts in the file, one that starts before it, one that ends before it in ticks in the project's tempo), but not
for content before the file's end, such as an audio event on a musical track that ends there in the file's tempo, also
one that ends after it only in the project's, one in musical mode on a linear track, also one that ends after it in
ticks in the project's tempo, and one on a musical track whose clip plays in musical mode that ends after it only by its
start in the file's tempo plus its length), undo and redo of such an import with the project's tempo, signatures and
tempo mode, a type 0 file kept in one track, the whole file in one part on a new track and on an instrument track at a
position and on a linear MIDI track in samples, refusing an audio track or `track` without `singlePart`, the file
tracks' MIDI channels on new MIDI tracks (Any for one of several channels, also without extraction, and for a single
part on a new track from several channels), the first patch and volume and pan of that channel (channel 1 for Any, the
`track`'s own channel for a single part) in a MIDI track's settings while other channels' and later events stay, none on
instrument tracks, a track of nothing but those kept without a part, and controllers in automation lanes with the
sustain pedal left in the part, in one undo step.
`tests/fileimport_tests.cpp` runs File > Import > MIDI File: Cancel, No at the left locator keeping the project's tempo
with Ignore Master Track Events on Merge, and Yes into a new project after the unsaved changes question, with the file's
tempo; and drops MIDI files with the default settings (the part at the drop's bar, the first patch extracted), as a
single part on the MIDI track dropped on, and on the track list at the project cursor, on the MIDI track of the row and
below the rows on a new track; and that a MIDI file that can't be read, dropped or chosen with File > Import > MIDI File
or Tempo Track, says why in the error dialog and imports nothing. `tests/preferences_tests.cpp` checks every preference
of the MIDI File page with the others, including the MIDI file export options' defaults, limits and saving in the
settings file and their page. For the import preferences: Use Settings imports without the dialog with the stored
options (on one track in an unsaved project; split with a name format and copied in a saved one; with Copy and Convert
off a 44.1 kHz file keeps its path and no copy job starts; with Convert alone it is converted into the project's `Audio`
folder at the project's sample rate with no copy job; the pool's Import Medium imports without the dialog and keeps a
file from outside the project where it is, with no copy job, as Copy off says; the selected track imports without the
dialog with the stored options; and files dropped on an audio track's lane import without the dialog, keeping a file
from outside the project where it is with Copy and Convert off and splitting a stereo file as the name format says), the
dialog starts from the settings and keeps its choices in them, Do not ask again skips the dialog next time and after a
restart until the setting is reset, and each Name Format chosen in the dialog names the split files. The preferences'
Editing > Audio page shows the settings, Use Settings imports with what it sets (a stereo file split as its Name Format
says, with Copy off as the page set it: Split Channels writes into `Audio` whatever Copy says, as the Use Settings test
shows with Copy on; and with Copy off a mono file that isn't split keeping its original path with no copy job), and its
Open Options Dialog brings the dialog back, starting from the same settings.
