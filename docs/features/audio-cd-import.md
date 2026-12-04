# Audio CD import

File > Import > Audio CD (reference manual pp. 360-363, #479) copies tracks of an audio CD, or sections of them, into
WAV files and imports them onto new tracks at the project cursor. This is its engine side; the dialog isn't there yet.

## Drives

`cd::Drive` (`src/platform/cd/drive.h`) is a drive with an audio CD: its audio tracks (number, first sector and
length; data tracks are left out) and their sectors, each 1/75 s of 44.1 kHz 16-bit stereo audio, read as they are.
`cd::drives` lists the OS's drives: drive letters of CD drives on Windows (`IOCTL_CDROM_READ_TOC`,
`IOCTL_CDROM_RAW_READ`), `/dev/sr*` on Linux (`CDROMREADTOCENTRY`, `CDROMREADAUDIO`), none on macOS yet. The device
is opened for each call, so a disc changed in between is read anew. `cd::audioTracks` turns the table of contents
of both into tracks: a track runs to the next entry, but an audio track that a data track follows ends 11400 sectors
before it, since on an enhanced CD the data track lies in a second session after the lead-out, lead-in and pregap
between them. Tests give the engine a fake drive with `Engine::setCdDrives`.

## Commands

`src/engine/media/audiocd.cpp`:

- `audioCd.drives` lists the drives by id (`D:`, `/dev/sr0`): the dialog's Drive pop-up.
- `audioCd.tracks` lists the audio tracks of the disc in a drive, by number with their length in sample frames at
  44.1 kHz: the dialog's #, Length and, at 4 bytes a frame, Size columns.
- `audioCd.import` takes the tracks to copy (the Copy column), each with `start` and `end` in sample frames from the
  track's start (Copy Start and Copy End, default the whole track) and a `name` (the CD Track column, default `Track`
  and its two-digit number), and `folder` (Destination Folder, default the project's media folder, or for a project
  without a file the folder its recordings go to, as for imported MP3 files, [file-import.md](file-import.md)). A
  job reads them into 16-bit stereo WAV files at 44.1 kHz, the CD's own format, named after them or a free name
  after it, then imports the files with `audioFile.import` at `position`, each on a new track named after it, or with
  `clipsOnly` into the pool only: one undo step, "Import audio files". The command returns the job at once; its
  result is `audioFile.import`'s with the files written. A read that fails, `job.cancel` or a failed import removes
  the files the job wrote. Reading is slow I/O, so it runs on the job's thread, as copying media does.
- `secure` (Secure Mode) reads each chunk of 25 sectors again until two reads in a row agree, 8 reads at most, and
  fails the job where they never do: a scratched disc reads differently each time. GNUbase does it the same way on
  every OS, where the reference has it on Windows only.

## The drive's cache

Most drives keep the sectors they read last in a cache and answer a read of them again from it, so a second read
would agree with a wrong first one (#2290). `cd::Drive::cacheSectors` says how many sectors a drive may cache: 3566
(8 MB) by default, more than most drives have, as the OS doesn't tell; 0 would mean reads always come from the disc.
Secure mode therefore reads a span of that many sectors plus a chunk once, then again chunk by chunk, so that each
chunk's first read is out of the cache when its second begins: twice the reads of a plain import for every full span.
Between two rounds over the chunks that don't agree yet, and for a section, or the end of one, shorter than the span,
it reads as many other sectors as the cache could still hold, next to the span (before it where the disc's audio has
enough, else after it; sectors there that can't be read don't count). So the last part of a longer section costs up to
a cache's worth of extra reads too, e.g. 3546 sectors for the 45 left after five full spans of a 4-minute track. A disc
shorter than the cache can't push a chunk out.

## Not yet

The Import from Audio CD dialog with its ruler, preview playback and Copied Files list; Speed and Eject CD; track
names from CD-Text or an online database; drives on macOS. Audio from video files and REX files need a library each.
Asking the drive for its cache size (MODE SENSE) or for reads that bypass it (Force Unit Access) instead of reading
other sectors.

## Checks

`tests/audioimport_tests.cpp` checks that an enhanced CD's last audio track ends before the gap to its data session, and
gives the engine a fake drive whose samples tell every frame and channel apart: it lists the drive and its tracks,
copies a section of a track that starts inside a sector and spans several reads and a whole track under a name into the
media folder bit for bit, imports them onto new tracks at the position as one undo step, and in an unsaved project into
its recordings folder and the pool only. The fake drive can cache the sectors it read last and answer reads of them from
there: secure mode reads a disc whose first read of each sector is wrong correctly where a plain read doesn't, a whole
track and a section at the disc's start shorter than the cache, and fails, leaving nothing behind, where reads never
agree; a read that fails removes the file; unknown drives and tracks, empty or too long sections and bad names are
refused.
