# AAF import

AAF files (Advanced Authoring Format) carry the tracks of a project between applications, mostly to and from video and
post-production workstations (reference manual pp. 1543-1546, #201). GNUbase imports the audio tracks of AAF files;
exporting them is not done yet.

## Commands

- `aafFile.tracks` lists the tracks of a file's composition mobs but their timecode tracks, as the AAF Import Options
  dialog shows them (reference manual p. 1544): name (empty without one), type (`audio`, `video` or `other`) and, for
  audio and video tracks, how many clips they have. Their indexes are what `aafFile.import`'s `tracks` are.

- `aafFile.import` imports audio tracks, all of them or those that `tracks` chooses by their index in that list. It
  works exactly as `omfFile.import` does ([omf.md](omf.md)), on the same exchange file model, as one undo step ("Import
  AAF file"): each audio track becomes a new linear audio track with an audio event per clip, the clips' fades become
  the events' (of the power `equalPower`, else `linear`), transitions become crossfades, the clips' gains the events'
  volumes or volume curves (or volume automation with `clipGainAsAutomation`), `importAllMedia` also adds the file's
  other audio media files to the pool, and `videoMarkers` adds a marker where each clip of a video track starts (video
  itself isn't imported). The differences from the OMF import are in the parameters' names, which follow the AAF Import
  Options dialog: `position` (Import at Cursor Position) with `placement` `position` (the default), `timecode` (Import
  at Absolute Position) places each clip at its own timecode in the project, and `absolute` (Import at Relative
  Position) puts the composition's start timecode at the project's start and keeps the clips' distances in time. A
  timecode before the project's start is refused; where the events reach past the project's end, the project gets
  longer.

Media files the AAF file contains (its essence data streams) are written into the project's media folder as the files
they are, in chunks, never held in memory as a whole; a project without a file writes them where it records. Media
files the AAF file only refers to are taken from where its locators say, or else from the AAF file's folder or its
folder "<AAF file's name> Media", as for the OMF import.

## Reading the file

`src/engine/aaf/cfb.cpp` reads the Compound File Binary container an AAF file comes in, and `src/engine/aaf/aaf.cpp`
reads the AAF objects in it into the exchange file model that the OMF reader fills too (`src/engine/omf/omf.h`), so the
import command (`src/engine/document/omfcommands.cpp`, shared with the OMF import) turns both into the project the
same way. Only the command thread reads files.

The container's header says the sector size (512 or 4096 bytes), the mini stream cutoff and the tables: the FAT, found
through the DIFAT in the header and in DIFAT sectors, the mini FAT for the streams shorter than the cutoff, and the
directory with its storages' names, classes, streams and sibling and child links. Every sector id a chain names is
checked against the file's size, and a chain that loops or leads out of the file is refused. A stream is read sector
by sector, or mini sector by mini sector from the root's mini stream, so an embedded media file is copied to its
target in pieces.

An AAF file's root storage's class tells that it is one (the file signatures for the two sector sizes). Its header
object leads to the content storage with the mobs and the essence data. Every object is a storage whose class is the
object's class and whose "properties" stream holds them: a header of the byte order, a version and the count, then an
index of the properties by their id, stored form and length, then the values. The stored forms the reader takes are
the ones it needs: integers, rationals, strings (UTF-16), booleans, AUIDs and weak references (a key that names a
property of the referenced object, a mob id or a data definition), strong references (the name of a child storage),
data streams (a byte order and the name of the child stream with the bytes), and vectors and sets of contained
objects (the name of a collection, an index stream "<name> index" with the elements' keys, and a child storage
"<name>{<key in hex>}" per element).

From the composition mobs the reader takes the mob slots: a slot's segment's data definition says whether its track
is audio, picture or timecode, and the timecode slot gives the composition's start timecode (its frames, rate, drop
frame). A track's segment is walked like an OMF sequence: components have their lengths in the slot's edit rate,
source clips play, transitions move the position back by their length since they overlap the components around them,
and fillers only take time; a nested scope plays its last slot's segment, a selector its selected alternate, and an
operation group its input segments with its gain on the clips they add. A source clip refers to a mob by its id and
a slot in it by the slot id; its start time counts in that slot's edit rate. The chain is followed through master mobs
down to the source mob: its essence data stream (matched by the mob id) is the media embedded in the file, and
otherwise its locators' URLs say where the media file is (a "file://" URL's path, with the leading slash of a Windows
path kept). A source clip's fades (FadeInLength and FadeOutLength, FadeType 2 of the power, else of the amplitude)
become the clip's. An operation group whose operation is an audio gain (mono or stereo) with a Level parameter gives
its clips their gain: a constant value, or a varying value's control points as the clip's gain curve.

The reader was written from the format's public description and checked against files built by the tests, not yet
against files from other applications: a file another reader handles that this one doesn't is a bug to report with
the file.

## Tests

`tests/aafimport_tests.cpp` writes its AAF files with a writer of its own, in both byte orders and with 512-byte and
4096-byte sectors, and imports them through the engine: the tracks list, an import of audio tracks with embedded media
and media found next to the file, fades, a dissolve crossfade, a constant gain as the event's volume and a varying
gain as its volume curve, placement at the file's timecode and relative to the project's start (refused before it),
`tracks`, `importAllMedia`, `videoMarkers`, the undo step, and refusals (not an AAF file, a missing file, a video
track, a missing media file, leaving nothing behind).
