# Project setup

The project setup holds the project's general settings (#78, reference manual pp. 128–130): its start time and length,
frame rate, time format and bar offset, sample rate, record bit depth and file type, stereo pan law and maximum volume.
The engine keeps them in the project; the dialog `resources/ui/project-setup.rml` edits them through engine commands,
so MCP and Lua scripts can do all it does.

## Engine

- **`project.set`** changes any of them, as one undo step, and `project.get` and `project.changed` have them at the top
  level: `sampleRate`, `panLaw` and `maxVolume` as before ([mixer.md](mixer.md)), and the settings of
  `ProjectSetup` (`src/engine/document/document.h`):
  - `recordFileType`: `wav` (the default), `broadcastWav`, `aiff` or `flac`, and `recordBitDepth`: `int16`, `int24`
    (the default), `int32`, `float32` or `float64`. They are what recording writes ([recording.md](recording.md)). Only combinations the audio
    file writer can write are accepted: AIFF only integers, FLAC 16 or 24 bit, 64 bit float only Wave; a change of
    the type that doesn't fit the bit depth needs both in one `project.set`.
  - `frameRate`: the timecode's, one of the reference's rates with names such as `25` (the default), `29.97`,
    `29.97dfps` and `30dfps` (`time::frameRateNames`).
  - `startTime`: the time that seconds, timecode and user frames show at the project start, in seconds (0 up to 24
    hours). `length`: how long the project is, in seconds (default 600, up to 24 hours, `g_maxProjectLength`);
    `track.import` moves it to the end of what it imports when that is later
    ([track-presets.md](track-presets.md)). `barOffset`: added to the bar numbers shown, -9999 to 9999.
  - `timeFormat`: the primary time format (p. 69): `barsBeats` (the default), `seconds`, `timecode`, `samples` or
    `userFrames`.
  - `hmtType` and `hmtDepth`: Hermode tuning's type for MIDI notes (MIDI only, pp. 130, 1103): `none` (the default),
    `reference` (pure 3/5), `classic` (pure 3/5 equalized), `popJazz` (3/5/7) or `baroque` (3/5 adaptive), and its
    overall degree of retuning, 0 to 100 percent (the default 100). [midi-modifiers.md](midi-modifiers.md) describes
    what the tracks with Apply Tuning and Use for Analysis do with them.
- They are saved in the project file's GNUbase entry (`gnubase.json` in the DAWproject container, as `toJson(Project)`
  writes it); files from before have the defaults. Undo and redo restore them with the other project settings
  (`ProjectSettings` in `history.h`) and announce them with `project.changed`.
- **A new sample rate**, from 8000 to 768000 Hz (`g_lowestSampleRate`, `g_highestSampleRate`), keeps linear positions at
  their time, as before; media files keep their sample rate and play at the wrong speed until they are conformed with
  `media.conform` ([pool.md](pool.md)). The dialog does both, as one undo step (below). `project.set` advertises the
  bounds in its parameter schema. A project file with a rate outside them opens at the nearest bound, keeping its
  GNUbase-only data. For a positive rate, linear positions, part lengths, automation points, markers, arranger,
  transpose and chord events and ruler offsets are rescaled to keep their time, rounded to samples and bounded to plus
  or minus `time::g_maxPosition`. A non-positive numeric rate opens at the lowest rate without rescaling sample counts,
  since it has no meaningful time scale. Missing or non-numeric rates retain the existing fallback to `project.xml`.
  `project.load` returns a `warnings` array naming the old and repaired rates and the timing policy used, empty when no
  repair was needed. The next save keeps the repaired native data.
- **The record bit depth** is in the render snapshot, so `audio.get` has it as `recordBitDepth` next to
  `projectSampleRate`, and `audio.changed` announces a new one, also after undo, for the status line's record format
  ([status-line.md](status-line.md)). The audio thread doesn't read it.

## Where the UI follows them

- **Time displays.** `ui::projectTime` and `ui::readTimeContext` read the frame rate, start time and bar offset into
  the `TimeContext`: timecode runs at the project's frame rate, `formatTime` and `parseTime` add the start time to
  seconds, timecode and user frames and the bar offset to bars, and the ruler's marks do the same
  (`src/ui/timeformat.h`). Lengths (`formatLength`, `parseLength`) count from zero. A typed position before the
  project start is no position. In bars and beats a minus before the bar number types a bar before bar 1, which a
  negative bar offset shows: "-3.1.1.0" with a bar offset of -4 is the project start; lengths take no minus. Samples
  count from the project start. `readTimeContext` changes the context only once it has read all of it.
- **The primary time format** (p. 317) is the project's `timeFormat`: the transport's primary display and the markers
  window show it. The transport's primary format menu, Exchange Time Formats, and a ruler menu choice with Ctrl (Cmd on
  macOS) held set it without an undo step (`project.setTimeFormat`; [transport-bar.md](transport-bar.md)). A ruler
  choice without Ctrl sets the ruler's format (p. 69). Ruler tracks keep theirs ([ruler-tracks.md](ruler-tracks.md)).
- **The snap grid** counts its seconds and frame lines from the start time, as the ruler's marks do, so they stay on
  the ruler's seconds and frames whatever the start time ([snap.md](snap.md)).
- **The event display's ruler** follows changes to the project's time format: `project.set`, `project.setTimeFormat`,
  and undo and redo of `project.set` make a new time format the snap settings' format and emit `snap.changed`; the
  ruler's menu picks one of its own meanwhile. The ruler's format is the snap settings' `format`, so a project opens
  with the one it was saved with ([event-display.md](event-display.md), [snap.md](snap.md)). Zoom Full and the overview
  line show the project's length, or up to the end of the last event if that is later.
- **The status line** shows the record format, e.g. "Record: 48 kHz - 24 bit", and a click on it opens the dialog.

## The dialog

- **Opening it.** Project > Project Setup..., Shift+S and a click on the status line's record format (p. 71)
  (`window.projectSetup`) show it in the settings window ([settings-window.md](settings-window.md)), where changes apply
  at once; the UI command `dialog.projectSetup`, without a default key, opens it as a dialog, modal, in the window it
  runs in. As for the studio setup dialog, there is one: running the
  command while it is open brings it and the window it is in to the front. With the user setting
  `project.runSetupOnCreateNewProject` on (the General page of the preferences, p. 128), it opens after the user
  creates a new project in the start screen: Create Empty Project, Create with a template, and File > New Project's
  start screen. Opening an existing project, startup, and internal project creation that is not the user creating a new
  project don't open it; Cancel leaves the new project as it is.
- **What it shows.** The reference's sections: Project Duration (Start, Length, as timecodes at the project's frame
  rate), Project Frame Rate, Project Time Displays (Time Format, Bar Offset), Record File Format (Sample Rate, Conform
  Audio Files, Bit Depth, Record File Type), Other Project Settings (Stereo Pan Law, Volume Max) and Hermode Tuning
  (HMT Type (MIDI only), HMT Depth (MIDI only); its whole number from 0 to 100 keeps the dialog open with the message
  otherwise). A value the lists don't have, such as a sample rate set through the engine, is added to its list. The
  Sample Rate drop-down marks a selected rate that the current audio device doesn't
  support in another color (p. 129), through the state class `unsupported` when the device is internally clocked; a
  device that is externally clocked accepts mismatches and marks none, and no device marks none either. The mark follows
  the selection as it changes.
- **OK and Cancel.** OK sends only what changed, with `project.set`, as one `history.transaction` named Project
  Setup; Cancel and Escape drop it. Timecodes are read at the frame rate chosen in the dialog; a Start or Length that
  isn't a timecode, a Bar Offset that isn't a whole number and what the engine refuses (for example FLAC at 32 bit
  float) keep the dialog open with the message in `#project-setup-message`.
- **Conform Audio Files** (on by default): with a new sample rate and media files at another rate, the dialog's
  transaction has a merge key of its own (`Project Setup <revision>`), and then it starts `media.conform`'s job with
  that key through the UI's binding (`gnubase.ui.command`), so the media files are converted to the new rate (p. 128:
  audio files must be converted to a new sample rate to play back properly) without holding up other commands. The
  pool opens and shows how the job goes, with Stop. The job's undo step joins the dialog's, so undo takes back both,
  unless something else was done before it ended. Conforming needs a saved project: without a project file and with
  a media file at another rate that isn't missing (`pool.get`'s `missingMedia`), the dialog says so and nothing
  changes. Once the dialog closed, the new sample rate stays whatever the job does: if it fails or is stopped, the files keep
  their rate and can be conformed later with the pool's Conform Files; if the dialog's step is undone while it runs, the
  project is no longer at the rate the files were converted to, so the job changes nothing and removes its files,
  and a redo brings back the rate alone. Off, the files keep their rate.
- **Get Frame Rate from Video** (p. 1529, [video.md](video.md)): the button beside the Project Frame Rate list asks
  `video.frameRateFromVideo` for the upper video track's first video file's rate, picks it in the list and relabels
  Start and Length at that rate, keeping their times. OK then sends the new rate and any typed Start or Length with
  `project.set` as one undo step, also in the settings window, which applies it at once; Cancel drops it. Without a
  video event, or with a variable-rate video, the engine's message shows in `#project-setup-message` and the frame rate
  stays as it was.
- **Timecodes in Lua.** The dialog's Lua formats and reads timecodes with `gnubase.ui.formatTimecode{seconds,
  frameRate}` (returns `text`) and `gnubase.ui.parseTimecode{text, frameRate}` (returns `seconds`, or nothing for text
  that isn't a timecode), which `app::AppUi` adds to the UI's Lua next to `gnubase.ui.command`, so it converts exactly
  as the time displays do.

## Not yet

- The reference's Time Offset for the other formats, Author and Company, and the project location with Show in
  Explorer.

## Tests

`tests/projectsetup_tests.cpp`: the sample rate schema advertises both bounds; the settings are set, announced, read by
the audio engine, undone and saved and loaded with the project; combinations recording can't write and values out of
range, an HMT Type the engine doesn't know and an HMT Depth outside 0 to 100 are refused; the time displays follow the
frame rate, start time and bar offset. In the app, the dialog shows the defaults and OK sends a changed bit depth, frame
rate, start, length, bar offset, pan law, maximum volume, HMT Type and HMT Depth as one undo step; Cancel drops a change
and an unreadable length or an HMT Depth outside 0 to 100 keeps it open with the message; a new sample rate keeps the
dialog open on an unsaved project with media, and conforms a saved project's audio file with the pool's job, which the
pool shows, undone in one step, and doesn't with Conform Audio Files off; an unsaved project whose only file at another
rate is missing, whether a clip uses it or not, the others at the new rate, takes the new rate without asking for a
save; the status line shows a new record bit depth, follows undo and opens the dialog with a click; Project > Project
Setup... opens it, and Escape closes it without a change; the Sample Rate drop-down marks the selected rate with
`unsupported` when the dummy device doesn't support it, follows the selection, and marks nothing while the device is
externally clocked; Get Frame Rate from Video reports a project without a video event and the engine's refusal messages
without ids or command names, adopts a video's rate, relabels the start and length, keeps a typed start and length
through the button and the frame rate list, applies the rate in one undo step on OK and drops it on Cancel, and
`video.frameRateFromVideo` reports the rate without changing the project (`tests/videotrack_tests.cpp`).
`tests/projectfiles_tests.cpp`: Run Setup on Create New Project is off by default and opens no dialog, on it opens
Project Setup for a Create Empty Project and a template, Cancel leaves the new project in place, and `project.new`
through the engine API or opening an existing project doesn't open it. `tests/preferences_tests.cpp`: the setting is a
preference, off by default and saved in the settings file, and the General page shows and changes it.
`tests/dawproject_tests.cpp`: `project.load` clamps rates below and above the bounds, reports each repair and preserves
the GNUbase-only data through another save and load; a linear marker at one second keeps its time at both bounds,
non-positive rates keep sample counts, and tiny rates saturate linear positions and ruler offsets safely while zero
stays zero and cycle markers keep a sample of length. Rates within the bounds, including the bounds themselves, and
already repaired files load without warnings. `tests/timeformat_tests.cpp`: the ruler's marks counting from the start
time and bar offset, the negative-bar round trip, and `readTimeContext` leaving the context as it was for a project it
can't read. `tests/markers_ui_tests.cpp`: cycle marker lengths with a start time, and the markers window in the
project's time format. `tests/eventdisplay_tests.cpp`: the ruler following the project's time format, and opening a
project with the ruler format it was saved with; Zoom Full and the overview line with the project's length.
`tests/snap_tests.cpp`: the seconds and frame grids counting from the start time, also through `snap.position`.
`tests/transportbar_tests.cpp`: the primary format menu and Exchange Time Formats setting the project's time format, and
the displays following it, also by undo and redo. `tests/uiapp_tests.cpp`: a format picked in the ruler's menu with Ctrl
sets the project's time format, without it doesn't.
