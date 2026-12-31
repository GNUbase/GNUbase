# AAF import and export

AAF files (Advanced Authoring Format) carry the tracks of a project between applications, mostly to and from video and
post-production workstations (reference manual pp. 1543-1547, #201). Kuhbeat imports and exports the audio tracks of
AAF files.

## In the project window

The dialogs share their Lua (`resources/ui/exchange-import.lua`, `exchange-export.lua`), layout and most strings with
those of OMF files ([omf.md](omf.md)).

- **File > Import > AAF...** (`file.importAaf`, `src/app/appexchange.cpp`) asks for the file, then whether to create a
  new project for it (`resources/ui/import-new-project.rml`; Yes asks about unsaved changes first), then opens the AAF
  Import Options dialog (`resources/ui/aaf-import.rml`): the file's tracks with a check box, their type and their name,
  Select All Tracks, Import All Media Files, and Import at Absolute Position (the default), at Relative Position or at
  Cursor Position, which can't be chosen for a new project, where the events go to their original timecode. AAF File
  Info shows the file's start timecode, its frame rate and its number of audio media files. Import Clip Gain as
  Automation and Create Markers for Video Events are there as in the OMF dialog. OK sends `aafFile.import`; a refusal
  shows in the dialog.
- **File > Export > AAF...** (`file.exportAaf`) opens the AAF Export Options dialog (`resources/ui/aaf-export.rml`) with
  the audio tracks, all checked, and the options of `aafFile.export`, then asks for the file (`.aaf` is added to a name
  without an extension) and sends the command. A failed export shows in the project error dialog.

## Commands

- `aafFile.tracks` lists the tracks of a file's composition mobs but their timecode tracks, as the AAF Import Options
  dialog shows them (reference manual p. 1544): name (empty without one), type (`audio`, `video` or `other`) and, for
  audio and video tracks, how many clips they have. Their indexes are what `aafFile.import`'s `tracks` are. It also
  gives what AAF File Info shows: `start` and `framesPerSecond` of the timecode, `media` and `embeddedMedia`.

- `aafFile.import` imports audio tracks, all of them or those that `tracks` chooses by their index in that list. It
  works exactly as `omfFile.import` does ([omf.md](omf.md)), on the same exchange file model, as one undo step ("Import
  AAF file"): each audio track becomes a new linear audio track with an audio event per clip, the clips' fades become
  the events' (of the power `equalPower`, else `linear`), transitions become crossfades, the clips' gains the events'
  volumes or volume curves (or volume automation with `clipGainAsAutomation`), `importAllMedia` also adds the file's
  other audio media files to the pool, and `videoMarkers` adds a marker where each clip of a video track starts (video
  itself isn't imported). The AAF Import Options dialog's positions are: Import at Absolute Position is `placement`
  `timecode`, which places each clip at its own timecode in the project; Import at Relative Position is `placement`
  `position` (the default) with `position` 0, which puts the composition's start at the project's start; Import at
  Cursor Position is `position` with the cursor's. `absolute`, which puts the composition's start at its own timecode
  in the project and keeps the clips' distances in time, isn't in the dialog. A timecode that places data before the
  project's start moves the project's start back to the earliest imported timecode, shifting the timeline with it;
  where the events reach past the project's end, the project gets longer.

- `aafFile.export` writes audio tracks into an AAF file. It chooses the tracks, the clips they play, their fades,
  crossfades, volumes and media files as `omfFile.export` does ([omf.md](omf.md)), with the same `tracks`, `range`,
  `embedMedia`, `copyMedia`, `mediaFolder`, `consolidate`, `handleLength`, `sampleSize` and `quantizeToFrames`; fades,
  volumes and clip names are always written, and the media files that it refers to where they are stay with the file as
  an OMF file's do ([omf.md](omf.md), #3318). `mutedEvents` (Export Muted Events with Volume -inf dB, off by default)
  writes muted events, and those of muted parts, with an amplitude of 0 instead of leaving them out. A track plays one
  clip at a time, so a muted event that hides nothing in playback fills only where nothing else plays; one that
  silences what lies behind it (`editing.treatMutedAudioLikeDeleted` off) keeps its place in front. Where
  `quantizeToFrames` moves an audible clip into a muted one before it, the muted one gets shorter.

Media files the AAF file contains (its essence data streams) are written into the project's media folder as the files
they are, in chunks, never held in memory as a whole; a project without a file writes them where it records. Media
files the AAF file only refers to are taken from where its locators say, or else from the AAF file's folder or its
folder "<AAF file's name> Media", as for the OMF import.

## Importing before the project's start

When `placement` `timecode` or `absolute` would put imported data before the project's start, `aafFile.import` moves
the project's start back to the earliest timecode of the data it imports instead of refusing it (reference manual
p. 1545). This happens in the import's undo step: undo puts the start time, the length and the whole timeline back in
one step.

The project's existing content keeps its timecode, so everything on the timeline moves later by the time the start
moved back: audio events and audio and MIDI parts (in inactive track versions too, with the positions that quantize
and slice origins remember), automation points and trim curves, markers, video events, the arranger, transpose and
chord tracks and the tracks' chord-follow sources, the tempo events in both tempo maps and the time signature events.
Linear positions move by that time in samples and musical ones by the ticks it takes at the first tempo of the active
tempo map. A tempo ramp that starts at the first tempo event gets a point where the prepended time ends so that the
ramp keeps its length and shape, and time signature events, which sit on bar lines, move by the nearest whole number of
bars. Musical content leaves the bar lines when the shift isn't a whole number of bars, since keeping the content's
timecode at the fixed tempo leaves no other way. The project's length grows by the same time so that its end keeps its
timecode, and further where the imported events reach past it. The transport's cursor, locators and unlocked punch
points move with the content too; as every transport change, they are not part of undo. A frozen track's freeze file
plays from the project's start whatever its events do, so the import is refused with the track's name while a track is
frozen; it is refused too while recording or counting in ("stop recording first"), since takes keep the sample where
they began. OMF import still refuses a timecode before the project's start.

## Reading the file

`src/engine/aaf/cfb.cpp` reads the Compound File Binary container an AAF file comes in, and `src/engine/aaf/aaf.cpp`
reads the AAF objects in it into the exchange file model that the OMF reader fills too (`src/engine/omf/omf.h`), so the
import command (`src/engine/document/omfcommands.cpp`, shared with the OMF import) turns both into the project the
same way. Only the command thread reads files.

The container's header says the sector size (512 or 4096 bytes), the mini stream cutoff and the tables: the FAT, found
through the DIFAT in the header and in DIFAT sectors, the mini FAT for the streams shorter than the cutoff, and the
directory with its storages' names, classes, streams and sibling and child links. Every sector id a chain names is
checked against the file's size, and a chain that loops (it can't be longer than the table it runs in) or leads out of
the file is refused; the root's chain of whole sectors, which holds the mini stream, is read once when the file opens.
Every directory entry's sibling and child links are checked when the file opens, those of unused entries too, as a
link of an entry in use may lead to one: a link is "no entry" or an entry of the directory, and a file with any other
is refused ("a directory entry links beyond the directory", #3277). The walk for a storage's child skips a link that is
no entry of the directory once more, and remembers the entries seen, so links that form a ring end the
walk. A stream is read sector by sector, or mini sector by mini sector from the root's mini stream, so an embedded
media file is copied to its target in pieces.

The container's signature says that a file is an AAF file, and its header object — the root storage's Header
property — leads to the content storage with the mobs and the essence data. Neither the root storage's class nor the
header's CLSID is the file kind in every file, so neither is checked. Every object is a storage whose class is the
object's class and whose "properties" stream holds them: a header of the byte order, a version and the count, then an
index of the properties by their id, stored form and length, then the values. The stored forms the reader takes are
the ones it needs: integers, rationals, strings (UTF-16), booleans, AUIDs and weak references (a key that names a
property of the referenced object, a mob id or a data definition), strong references (the name of a child storage),
data streams (a byte order and the name of the child stream with the bytes), and vectors and sets of contained
objects (the name of a collection, an index stream "<name> index" with the elements' keys, and a child storage
"<name>{<key in hex>}" per element).

From the composition mobs the reader takes the mob slots: a slot's segment's data definition says whether its track
is audio, picture or timecode (either the current or the older ids many files use), and the timecode slot gives the
composition's start timecode (its frames, its frames per second as a UInt16, drop frame or not; whether the frames
run slow follows from the slot's edit rate, 30000/1001 and the like). A track's segment is walked like an OMF
sequence: components have their lengths in the slot's edit rate, source clips play, transitions move the position
back by their length since they overlap the components around them, and fillers only take time; a nested scope plays
its last slot, which is a segment itself, a selector its selected alternate, and an operation group its input
segments with its gain on the clips they add. A source clip refers to a mob by its id, stored as plain data of 32
bytes, and a slot in it by the slot id; its start time counts in that slot's edit rate. The chain is followed through
master mobs down to the source mob: its essence data stream (matched by the mob id, a child stream of the essence
data object) is the media embedded in the file, and otherwise its locators' URLs say where the media file is (the
URL's path: the scheme and a host such as "localhost" taken off, percent escapes like %20 decoded, and the leading
slash of a Windows path kept off). A source clip's fades (FadeInLength and FadeOutLength, FadeType 2 of the power,
else of the amplitude) become the clip's. An operation group whose operation is an audio gain (mono or stereo)
with an Amplitude parameter gives its clips their gain: a constant value, or a varying value's control points at
shares of the group's duration, from 0 to 1, as the clip's gain curve.

The reader was written from the format's public description and checked against files the tests write and against
`tests/data/pyaaf2-mix.aaf`, written by another implementation (pyaaf2): a file another reader handles that this
one doesn't is a bug to report with the file.

Not supported yet: raw PCM essence, which has no file header of its own, gets the extension `.wav` and is then refused
as a media file.

## Writing the file

`exportExchangeFile` (`src/engine/document/omfcommands.cpp`) collects the export's tracks and media files
(`src/engine/omf/exchangeexport.h`) for both kinds of files, `src/engine/aaf/aafwriter.cpp` makes AAF objects of them,
and `src/engine/aaf/cfbwriter.cpp` writes the container.

A composition mob has a sound slot for each track at the project's sample rate and a timecode slot. Its clips refer to a
master mob for each pool clip, named after it, whose slot also counts at the project's sample rate, so that a clip's
start time means the same whether a reader takes it in the clip's own edit rate or in the referenced slot's. The master
mob plays the source mob of the media file, which has a WAVE or AIFC descriptor with the file's header (only the chunks
that say how the samples are stored, as a value has at most 64 KiB). Embedded media files are whole WAV or AIFF files in
an essence data stream, others are named by a network locator (`file://localhost/C:/A%20file.wav`). Clips have the
fades, a clip with a volume or volume curve is in a mono audio gain with a constant or with control points and linear
interpolation. A linear crossfade over the whole overlap becomes a transition with a mono audio dissolve, any other one
a mono audio mixdown of the clips with their own fades.

AAF files describe themselves, and other readers rely on it: the meta-dictionary defines the classes, properties and
types in use, the dictionary the data kinds, operations, parameters, interpolation and containers, and the root's
`referenced properties` stream has the paths to the sets of definitions that weak references name.
`src/engine/aaf/aafdefinitions.h` lists the definitions with the ids and names of the format's object specification,
only those the export needs: a new property must be added there first.

The container has 4096-byte sectors, which allow files of 2 GiB and more, and leaves the sector free that Windows locks
in such files. The parts are laid out before the first byte is written, so embedded media files are copied into the file
in pieces.

Not exported: track volumes, automation, warping (warped clips are written as if they played unwarped) and video.

## Tests

`tests/aafimport_tests.cpp` writes its AAF files with a writer of its own, in both byte orders and with 512-byte and
4096-byte sectors, storing the values as real files do (the root storage's class of the Root class, the source ids as
plain data, the timecode's frames per second as a UInt16, the gain's Amplitude parameter, the control points' times as
shares of the group's duration), and imports them through the engine: the tracks list, an import of audio tracks with
embedded media and media found next to the file, fades, a dissolve crossfade, a constant gain as the event's volume and
a varying gain as its volume curve, a nested scope, the older data definitions, placement at the file's timecode and
relative to the project's start, a timecode before the project's start moving the start back and shifting the project's
content, both tempo maps and undo, refusing a frozen track and a running or counting-in recording, `tracks`,
`importAllMedia`, `videoMarkers`, the undo step, and refusals (not an AAF file, a missing file, a video track, a missing
media file, leaving nothing behind). It also reads `tests/data/pyaaf2-mix.aaf` (made with pyaaf2), which has two tracks,
an embedded and a referenced media file, a gain with a curve, a dissolve and a 30 fps timecode, and checks the container
itself: a stream of many sectors read back whole, a directory whose links form a ring, which the walk ends, and
directories with a link that leads out of them or is negative, in an unused entry that the root leads to and in an
entry in use, which the open and `aafFile.tracks` refuse. The
export's tests import what it wrote, check that every weak reference names a definition the file has, and on Windows
open the whole container with the system's own reader. An exported file that another application can't read is a bug to
report with the file.
