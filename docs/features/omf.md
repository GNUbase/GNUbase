# OMF import and export

OMF files (Open Media Framework Interchange) carry the audio tracks of a project between applications, mostly from
video and post-production workstations (reference manual pp. 1549-1553, #202). GNUbase imports and exports the audio
tracks of OMF 1.0 and 2.0 files.

## In the project window

- **File > Import > OMF...** (`file.importOmf`, `src/app/appexchange.cpp`) asks for the file, then whether to create a new
  project for it (`resources/ui/import-new-project.rml`; Yes asks about unsaved changes first), then opens the OMF Import
  Options dialog (`resources/ui/omf-import.rml`): the file's tracks with a check box, their type and their name, Select
  All Tracks, Import All Media Files, Import Clip Gain as Automation, and Import at Timecode Position or at Absolute
  Time. The manual asks after OK whether to create markers for the file's video events; here that is a check box, Create
  Markers for Video Events, disabled for a file without any. OK sends `omfFile.import`; a refusal shows in the dialog.
- **File > Export > OMF...** (`file.exportOmf`) opens the OMF Export Options dialog (`resources/ui/omf-export.rml`) with
  the audio tracks, all checked, and the options below, then asks for the file (`.omf` is added to a name without an
  extension) and sends `omfFile.export`. A failed export shows in the project error dialog.

The Lua of the options dialogs is in `resources/ui/exchange-import.lua` and `exchange-export.lua`, which the AAF ones
share.

## Commands

- `omfFile.tracks` lists the tracks of a file's compositions but their timecode tracks, as the OMF Import Options dialog
  shows them (reference manual p. 1550): name, type (`audio`, `video` or `other`) and, for audio and video tracks, how
  many clips they have.
- `omfFile.import` imports audio tracks, all of them or those that `tracks` chooses by their index in that list (the
  dialog's Import column). Each becomes a new audio track with the track's name, linear since an OMF file's times are
  in seconds, not in beats, and with the channels of its first clip's media file. Each clip becomes an audio event at
  its time from the composition's start plus `position` (sample frames from the project start, default 0), playing the
  part of the media file the clip refers to, cut at the file's end. One media file and one clip in the pool serve all
  the events that play it. A clip's fades (its FadeInLength and FadeOutLength) become the event's, `equalPower` for a
  fade of the power (FadeType LinearPower) and `linear` for the others, the fade in first where both don't fit. The
  import is one undo step ("Import OMF file") made of the `media.add`, `clip.add`, `track.add`, `audioEvent.add` and
  `audioEvent.setFades` a client would send.

Media files the OMF file contains are written into the project's media folder as the WAV or AIFF files they are, named
after their source; a project without a file writes them where it records (`unsavedMediaFolder`, as `audioFile.import`
does with the files it converts). Undo leaves them on disk, as for `audioFile.import`; a failed import removes them.
Media files the OMF file only refers to are taken from where it says they were, or else from the OMF file's folder or
its folder "<OMF file's name> Media" (where the export's Copy Media puts them) by the name of that path or of the
source, since files often travel in a folder beside the OMF file and the path of another computer means nothing here.

`importAllMedia` (Import All Media Files) also adds the file's audio media files that no imported clip plays to the
pool, each with a clip: those of the tracks not chosen and those no track uses. With an empty `tracks` it imports only
media.

- **Placement.** With `placement` `timecode` (Import at Timecode Position) each clip goes to its own timecode in the
  project: the same hours, minutes and seconds and the same part of a second in frames, whatever the two frame rates
  are; in a drop-frame project, the labels it skips at the start of a minute become the first one there is. With
  `absolute` (Import at Absolute Time) the timecode of the composition's start goes there and the clips keep their
  distances in time, which differs only where one of the rates is pulled down. A composition's start is the first
  timecode of its timecode track; without one it is the project's start. A timecode before the project's start is
  refused. Where the events reach past the project's end, the project gets longer.
- **Transitions** become crossfades between the two clips' events (`crossfade.set`) where the clips overlap: a dissolve
  is a linear equal gain one, a mixdown has the clips' own fades there (`equalGain` or `equalPower` when both are of the
  same kind, else `custom`), and `equalPower` without any. A dissolve between a clip and a filler is the clip's linear
  fade in or fade out over the transition's length.
- **Volume.** A clip in a Mono Audio Gain effect gets that gain as its event's volume, or as its volume curve where it
  changes; with `clipGainAsAutomation` (Import Clip Gain as Automation) as volume automation of the new track instead,
  with the events at 0 dB. The manual only says what the option does when it is on; without it the gain stays with the
  clips, as Export Clip-Based Volume writes it.
- **Names.** An event is named after its clip's master mob where that isn't the media file's name.
- `videoMarkers` adds a linear marker track, Video, with a marker where each clip of the file's video tracks starts.

`omfFile.export` writes audio tracks into an OMF file (the OMF Export Options dialog, pp. 1551-1553): every audio
track or those `tracks` names (an empty list exports none), in track order, each with what it plays as playback plays
it: events in a part are cut to the part, a muted part's are left out, and where events overlap the one in front of
the stack plays (`stackKey`, as in `makePlaylist`), so a short event over a long one cuts a gap into it. A muted event
plays nothing; with `editing.treatMutedAudioLikeDeleted` off it also silences what lies behind it. `range` (`start`
and `end` in sample frames, the From Left to Right Locator option) exports only what lies in it, moved to the file's
start. With `embedMedia` (the default, Export All to One File) the media files go into the OMF file: WAV and AIFF files
as they are, and media files in other formats decoded to WAV at their sample rate and channels, so the file is
self-contained; without it (Export Media File References) the file refers to them by their path. A media file that can't
be read is refused before anything is written. The composition has a timecode track that starts at the project's start
time, or at the range's start, rounded to a frame.

- `copyMedia` (Copy Media) copies the media files the OMF file refers to into `mediaFolder` (the Media Destination
  Path), by default the folder "<file's name> Media" next to the OMF file (Subfolder Next to Exported File), each once
  and under a free name, and refers to the copies. Media it embeds aren't copied. A failed export removes the copies.
  The media files it refers to where they are, without `copyMedia`, stay with the file: they are no new files then, so
  closing the project without saving doesn't delete them ([project-files.md](project-files.md), #3318).
- `fades` (Use Fade Curves, on by default) writes each event's fade in and fade out into the source clip that plays
  its start or its end (OMFI:SCLP:FadeInLength and FadeInType, and the same for the fade out), in project samples.
  OMF knows fades of the amplitude, which linear, S-curve and exponential fades come closest to, and of the power, which
  logarithmic and equal power fades come closest to; drawn curves are left out. Where the export cuts an event, by the
  range, the stack, its part or quantizing, the cut end has no fade. A crossfade that plays as a whole becomes a
  transition with a Mono Audio Mixdown effect, whose two clips overlap and have its fades; one that the range, a part or
  another event cuts, or that starts before the one before it ends, stays a cut. Where a crossfade plays, the two events'
  own fades at its ends are left out, as they don't play.
- `clipVolume` (Export Clip-Based Volume, on by default) puts a clip whose event has a volume or a volume curve into a
  Mono Audio Gain effect, with a constant or with control points that straight lines join; a bent stretch of the curve
  gets 16 of them.
- `clipNames` (Export Clip Names, on by default) names the clips' master mobs after the pool clips.
- `consolidate` (Consolidate Events) writes a WAV file for each portion of a media file that a clip plays, with
  `handleLength` milliseconds (Handle Length) on both sides as far as the media file goes, instead of the whole file.
- `sampleSize` (Export Sample Size) converts media files that don't have 16 or 24 bits to WAV files that do. The manual
  doesn't list the sizes; these are the two that OMF applications read. The files of these two options go into the OMF
  file, or into the media folder, also without `copyMedia`.
- `version` 1 writes an OMF 1.0 file, which has no clip names, fades, transitions and volumes (all "OMF 2.0 only" in the
  manual), so that crossfades are cuts there.
- `quantizeToFrames` (Quantize Events to Frames) moves each clip to the nearest frame of the project's frame rate,
  counted from the file's start; where a clip would then overlap the one before, what overlaps is cut off its start. A
  crossfade's transition and fades fit the overlap that is then left, and without one it is a cut.

Not exported: warping. Warped clips are written as if they played unwarped.

`collectExport` finds the tracks' clips and the media files for `aafFile.export` too ([aaf.md](aaf.md)), into the model
in `src/engine/omf/exchangeexport.h`; `writeOmf` makes an OMF file of it.

## Reading and writing the file

`src/engine/omf/omf.cpp` reads the file; the command (`src/engine/document/omfcommands.cpp`) turns what it finds into
the project. The AAF reader fills the same model (`src/engine/omf/omf.h`, [aaf.md](aaf.md)) and the same import command
works on it. An OMF 2.0 file is a Bento container: the values of its objects' properties lie anywhere in the file, and a
table of contents at its end, found through the 24-byte label that ends the file, says which object, property and type
each value belongs to. Files of 4 GiB or more have a minor version of 1 and give the table's size as 0 in that label,
and have its 64-bit offset and size in an extended label of 24 bytes before it. Property and type names are objects of
their own that hold the name; references between objects are keys into a list of (key, object) pairs that the
referencing object, or an object its reference list names, holds; a reference list's ID entry comes before the value it
belongs to (or after it in older files), and pairs with the object before the key are read too. Values have 4-byte or
8-byte offsets (table of contents codes 5 to 8, and 25 and 26 with 8-byte lengths), in pieces that a continuation entry
may extend; filler bytes (0xFF) are skipped. Everything is in the byte order the label's version number shows. The
reader keeps the values' places in the file and reads them when they are asked for, so embedded media are copied from
the OMF file in chunks and never held in memory.

From the composition mobs it takes the mob slots with a track description: their segment's data kind says whether a
track is audio. An audio track's segment is a sequence of components with lengths in the slot's edit rate: source clips
play, transitions move back by their length, since they overlap the components around them, and fillers and anything
else only take time; a nested scope plays its last segment, an effect its input (argument -1) and a selector its
selected alternate. A source clip refers to a mob and a track in it by ID; the clip's start time counts in the edit rate
of the clip's own track, from the origin of the track it refers to. The chain is followed through master mobs down to
the source mob whose media descriptor has a sample rate, a file. Its media is embedded when a media data object (`WAVE`
or `AIFC`) has its mob ID, and otherwise found through its locators' path names, or for Mac locators their file names.

In an OMF 1.0 file (the label's major version is 1) the class of an object is its `OMFI:ObjID`, mobs are all `MOBJ` and
have tracks (`TRAK`) instead of slots, whose component has the track's name, kind (a number: 1 picture, 2 sound, 3
timecode) and edit rate, lengths are `OMFI:CLIP:Length`, sequences `OMFI:SEQU:Sequence` and a source clip's reference
`SourceTrack` and `SourcePosition`. A mob with a media description (`PhysicalMedia`) is a source mob, one that no source
clip refers to a composition, and any other a master mob. The export's 1.0 files have no master mobs: their clips refer
to the source mobs.

The export (`src/engine/omf/omfwriter.cpp` writes the container) puts a composition mob with a track for each exported
track at the project's sample rate, whose clips refer to a master mob for each pool clip (named after it), which plays
its media file's source mob. Mob IDs are a random major number for each export and the mob's number, since an ID names a
mob across files. A source mob's media descriptor (`WAVD` or `AIFD`) holds in its Summary the media file's header up to
the samples, which readers take the media's format from. Media files in other formats are embedded as WAV files at their
sample rate and channels, whose headers describe them; when not embedded, a WAV header of their format describes them
and they are referenced. Its IsOMFI says whether the samples are in the OMF file (embedded) or behind its locator
(referenced). Embedded media are copied into the file in chunks when it is saved; the 32-bit offsets of the container
limit an exported file to 4 GiB (the reader also reads larger ones). A header object lists the mobs and the media data.
The import's tests (`tests/audioimport_tests.cpp`) write their files with the same writer, in both byte orders, with
references in the object and in a reference list (the list's ID before the value or after the object's first value),
8-byte value offsets (codes 7 and 8, with continuation pieces), reference data pairs in either order and the object
class before or after the other properties, and in the form of files of 4 GiB or more (small files with the extended
label and codes 25 and 26).

The reader was written from the format's description and checked against files built by the tests (both byte orders,
references in the object and in a reference list, its ID before or after the value, a table of contents in 1 KiB blocks,
8-byte value offsets, object-first reference pairs, classes after their properties, clips in an effect and in a nested
scope, a selector, a Mac locator's file name, and the extended label with 8-byte lengths, of which only small files were
read, none of 4 GiB or more), not yet against files from other applications, and neither was the export: a file another
reader handles that this one doesn't, or an exported file another application can't read, is a bug to report with the
file.
