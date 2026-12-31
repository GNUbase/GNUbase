# Object-based audio and ADM

Object-based audio with the ADM object structure saved in the project and the ADM authoring window (#189, reference
manual pp. 837–854, 1547). Exporting beds and objects as an ADM Broadcast Wave file is below; the panner that places
objects is in [surround.md](surround.md), the render behind the export in [mixdown.md](mixdown.md).

## Object structure

The project keeps the ADM object structure (`AdmStructure` in `src/engine/document/document.h`): one bed at most and up
to 128 audio objects, in the order they were added (pp. 837, 839), with the object groups available. Each item is an
`AdmObject`: `id` (the item's id in the project), `bed` (true for the bed), `name`, `track` (its source track, any
audio, group or instrument track, or 0 for none), `group` (one of the structure's groups, or empty for none) and
`objectId` (the ID a renderer uses, from 1 to 128, unique in the structure). The default groups are Dialog, Music,
Effects and Narration (p. 852). An item's source track must be an audio, group or instrument track with a channel, and
no two items share one. Adding items gives them the lowest free object ID that leaves out the inputs the other items
take and has room for the item's own source: the bed takes one input per speaker of its format, a stereo source two and
a mono one (pp. 837, 844). Changing an item's source moves its ID to the lowest one where its inputs fit if they no
longer do. An ID set by hand checks only that it is free; the export refuses inputs that overlap or pass 128, also after
a source track's format changes. Objects are named `Object N`, one more than the number of audio objects, skipping a
name in use, and the bed is `Bed`. Edits are undo steps, saved with the project in `gnubase.json` (`adm`), and announce
`adm.changed` with the whole structure, which `project.get` has too.

The commands, in `src/engine/document/admstructure.cpp`:

- **`adm.get`** returns `{objects, groups, trimDownmix}`: each item as `{id, bed, name, track, group, objectId}`,
  the group names and the renderer's trim and downmix settings below.
- **`adm.addObjects`** adds `count` objects (1 by default, at most 128 in the project), named and numbered as above.
- **`adm.addBed`** adds the bed, with `name`, `track`, `group` and `objectId` if given. A second bed is refused.
- **`adm.set`** changes an item's `name`, `track`, `group` or `objectId`. An empty `group` removes its group and 0 as
  `track` removes its source.
- **`adm.remove`** removes the items whose ids are in `objects`, bed or objects, freeing their object IDs.
- **`adm.createFromTracks`** adds an object for each track in `tracks` (Create Objects from Selected Tracks, p. 849),
  with the track as its source and its name as its own.
- **`adm.applySourceTrackName`** names each item in `objects` after its source track (p. 849); items without one keep
  their names.
- **`adm.setGroups`** replaces the object groups with unique non-empty names. Items in a removed group lose it.
- **`adm.setTrimDownmix`** changes the renderer's trim and downmix settings (pp. 845-846, 850): `stereoMode`,
  `surround51Mode` and partial `downmixes` entries, each with `automatic` and its trims and balances. An empty change
  is no edit; each edit is an undo step and announces `adm.changed`.

Removing a track leaves its item in the structure without a source track and announces `adm.changed`, as the other
changes to the structure do. A saved structure is checked on load: items without a usable id, a second bed, unknown
tracks or groups, and duplicate ids or object IDs are repaired or dropped, each with a warning. Object IDs that aren't
usable get the lowest free ones, and entries over the limit or without a free ID are dropped.

## ADM export

`adm.export` (`src/engine/audio/admexport.cpp`) writes a bed, objects or both as one 24-bit WAV file at the project's
sample rate, as a cancellable job. It renders with `mixdown.export`'s private render: the bed as it plays, and the
objects from its render point `fader`, after the fader and the mute and before the panner. A bed is stereo, LRC, 5.0,
5.1, 7.0, 7.1, 7.0.2 or 7.1.2 (p. 839). Each mono object takes a file channel after the bed's; a stereo channel becomes
two objects, `<name> L` and `<name> R`, each with its own position. There can be 128 objects (p. 837), and the bed and
objects together take at most 128 renderer inputs (p. 838): the bed one per speaker and each object one per file
channel, so a ten-channel bed leaves 118 objects. An object whose channel plays into the bed is refused, since the file
would have it twice, and so is one with a plugin in a post-fader slot that is active and not bypassed, since the file
would lack it. The file's folder is created if needed.

With `structure` true, no `bed` or `objects` are given, and the bed and objects of the object structure saved with the
project are exported from their source tracks and names. Each item's `objectId` is the renderer input of its first
channel (p. 837): the bed takes one input per speaker of its format and a stereo source two, the inputs after the object
ID, as each channel of a source track has an individual object ID (p. 844). The bed's channels come first in the file,
then the objects in object ID order; without the structure, renderer inputs are numbered from 1 in file order. An item
without a source track is refused, and so are renderer inputs that pass 128 or overlap another item's. Everything
`adm.export` refuses for its parameters is refused here too.

Positions are the room of the surround panner, ADM's cartesian one, so `pan`, `front` and `height`, with a stereo
channel's `width` and `rotation`, are the object's X, Y and Z. They follow their automation in blocks of 10 ms, between
whose ends a renderer interpolates; blocks that stay in place are joined. The job works them out, as that takes a while
for many objects. A step in the automation so takes up to 10 ms. `panBypass` puts the object in front. The panner's
Object Mode settings (p. 854) are written in each of the object's blocks: zones that are off exclude that wall's area
in `zoneExclusion` (`Front`, `Rear`, `Left`, `Right`), Speaker Snap is a `channelLock` with `maxDistance` 2 and Object
Size sets `width`, `height` and `depth` to its share of the room, unless Speaker Snap is on.

The `axml` chunk (`src/engine/audio/admdocument.h`) has the Audio Definition Model of ITU-R BS.2076-2: a programme with
one content, an audio object for the bed (type DirectSpeakers, with BS.2051's speaker labels) and for each object (type
Objects), with their pack, channel, stream and track formats, all defined in the file. Each audio object's ID is `AO_`
plus 0x1000 and its renderer input in hex, so the inputs follow the structure's object IDs. The `chna` chunk (BS.2088)
ties each file channel to its track, format and pack. Files over 4 GB are RF64, as other exports. The renderer's trim
and downmix settings go in an application-specific `audioFormatCustomSet` of an `audioFormatCustom` element next to
`audioFormatExtended` inside `format` (ITU-R BS.2388-6, section 6.3), so `audioFormatExtended` holds only the standard's
elements (BS.2076-3, table A1-60). The set has ID `AFC_1001`, the name `GNUbase renderer trim and downmix`, the type
`CUSTOM_SET_TYPE_GNUBASE_RENDERER_TRIM_DOWNMIX` and version `1`, and holds a `rendererTrimDownmix` element with
`stereoMode` and `surround51Mode` attributes and a `downmix` child for each configuration with its `name`, `automatic`,
`surroundTrim`, `heightTrim`, `overheadBalance` and `listenerBalance` attributes, in dB and from -1 to 1 with three
decimals. Other programs' renderers don't read this set.

## Renderer trim and downmix

The project keeps the ADM renderer's static trim and downmix settings (`AdmTrimDownmix` in `document.h`, pp. 845-846,
850), saved with the project in `gnubase.json` (`adm.trimDownmix`) and exported in its ADM files. The downmixes are
those of the Trim and Balance Settings, `stereoDirect`, `surround51Stereo`, `surround512`, `surround514` and
`surround71` (Stereo Direct, 5.1/Stereo, 5.1.2, 5.1.4 and 7.1). Each has `automatic`, on by default, which uses the
renderer's default trim and balance values, and when it is off `surroundTrim` and `heightTrim` from -12 to 0 dB,
lowering the surround and height channels, and `overheadBalance` and `listenerBalance` from -1 to 1, which move the
overhead or listener-plane surround content towards the front at 1 or the rear at -1 when it is folded down, as the
panner's `front`. The downmix control settings are `stereoMode`, the rendering mode for stereo downmixes from 5.1:
`loro` (Lo/Ro, the default), `ltrt` (Lt/Rt) or `direct` (rendered to stereo directly); and `surround51Mode`, the
rendering mode for downmixes to 5.1: `standard` (the default, a 7.1 render whose side and rear surrounds are added),
`matrix` (the same with matrix coefficients) or `direct` (rendered to 5.1 directly). `adm.setTrimDownmix` changes any of
them, with partial entries for a downmix; the settings are an undo step, announce `adm.changed` and `adm.get` has them
as `trimDownmix`. A saved value that isn't a number, out of range or not one of the modes is reset to its default with a
warning, as the other repairs of the structure. `adm.export` writes the project's settings, with or without `structure`,
into an application-specific set that other programs' renderers don't read (see above).

## ADM authoring window

`resources/ui/adm-authoring.rml` is the first part of the ADM authoring window (pp. 848–853), in a window of its own:
Project > ADM Authoring, the UI command `window.admAuthoring`, closes or opens it (`AppUi::toggleAdmAuthoring`). Its
Format shows Dolby Atmos. Count and Add Objects add that many objects; Add Bed adds the bed and is disabled while the
project has one; Remove removes the selected rows; Functions has Create Objects from Selected Tracks, which runs
`adm.createFromTracks` for the tracks selected in the project window, and Apply Source Track Name, which runs
`adm.applySourceTrackName` for the selected rows. The list shows each item's kind (Bed or Object), Name, Source Track,
Object Group and Object ID, in controls that `adm.set` changes: a source track's list has the project's audio, group and
instrument tracks and None, in the project's track order, leaving out tracks that other items use, and the group list
has the structure's groups and None. Names and Object ID fields commit with Enter or when they lose the focus; an
unedited field that has the focus follows a change from elsewhere, such as an undo, and leaving it doesn't set its old
value again, even when making the rows again removes the focused row. The engine's message shows for a command it
refuses. The script follows `adm.get`, `adm.changed`, `project.reset` and track events, including `track.moved` and
`track.reordered`, keeping the rows and their fields in place when only values change so a focused field stays, and
refilling a row's lists only when its tracks, their names, their order or the groups change. Track and group names in
the lists are marked `data-i18n-user`. Export ADM File opens the OS's save dialog for a `.wav` file and runs
`adm.export` with `structure` true for the saved object structure, showing a refusal of the command in the message; a
job that fails later shows its progress with Cancel and its error in the project window.

## Checks

- `tests/adm_tests.cpp`: the object structure's commands, refusals, events, undo and redo, groups, names, source tracks,
  saving and loading, a removed source track, the 128-object and object-ID limits, a loaded structure's repairs, a bed
  and mono and stereo objects exported with their audio, `chna` entries, ids that all refer to something, speaker labels
  and positions, automated positions in blocks that meet, joining blocks, what is refused, the 128 renderer-input limit
  for the bed and objects together, automatic object IDs that leave room for beds and stereo sources, an object ID
  moving when its source becomes wider, exporting the saved structure with the object IDs of its renderer inputs and
  its refusals, the Object Mode's zones, Speaker Snap and Object Size in the metadata, and the renderer's trim and
  downmix settings: their defaults, changes, refusals, `adm.changed`, undo and redo, saving and loading, repairs on
  load, their `audioFormatCustomSet` in exported ADM files and that `audioFormatExtended` has only the standard's
  children.
- `tests/adm_ui_tests.cpp`: the ADM authoring window opened by `window.admAuthoring`, with Create Objects from Selected
  Tracks and Apply Source Track Name, Source Track, Object Group and Object ID choices with a refused ID's message,
  Export ADM File with the OS's save dialog and a refused structure's message, through the UI automation API.
- `tests/lua/ui/adm.lua`: the window's list adding, renaming and removing objects and the bed, a name typed letter by
  letter and undone once, an empty name refused, an object ID of two digits whose first digit is in use, a focused Name
  or Object ID field following an undo elsewhere without setting its old value again, also when the rows are made again
  and redo still works, the Source Track lists following a track move, undo and redo, its Add Bed button and Close.

## Not yet

The setup assistant (pp. 840–842); the renderer's own panel, object view, loudness and binaural settings and their
metadata (pp. 845–852); the Trim and Downmix Editor, Binaural Render Mode for Beds, Object Group Editor and Settings
dialogs, and the Open/Close Source Track Panner column (pp. 850–853); a renderer that applies the saved trim and downmix
settings for playback or encoding (p. 850), which our export writes into an application-specific `audioFormatCustomSet`
that other programs' renderers don't read; objects from surround channels (p. 845); external renderers over object
busses, the object bus column and auto-connect; multi-objects from sources with more than two channels (p. 844); the
object groups and other window settings in the ADM file; choosing a source track doesn't take its signal out of the
bed (p. 838), so an object whose track still plays into the bed's group is refused at the export. The panner's Object
Mode panel and its tests are in [surround.md](surround.md).
