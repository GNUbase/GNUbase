# Audio CD import

File > Import > Audio CD (reference manual pp. 360-363, #479) copies tracks of an audio CD, or sections of them, into
WAV files and imports them onto new tracks at the project cursor.

## The dialog

`file.importAudioCd` opens the Import from Audio CD dialog (`resources/ui/import-audio-cd.rml`), whose Lua runs the
commands below:

- **Drive** lists the drives; **Read Disc** reads the chosen one's disc again, as after putting in another CD, and
  **Eject CD** opens it. **Speed** and **Secure Mode** go with the copy.
- **The track list** has the reference's columns: Copy, #, CD Track (a text field), Length, Size, Copy Start and Copy
  End. A track is named after its title in the disc's CD-Text, else after **Default Name** and its two-digit number,
  until the user types a name.
- **The ruler** is two sliders, the Left Marker and Right Marker of the selected track, each with a field that takes
  seconds. The right marker stays at least a sector (1/75 s) after the left one. Play Tracks plays between the markers,
  Play from Left Marker from the left one to the track's end, Play to Right Marker the last two seconds before the
  right one, and Stop Playback ends it, as closing the dialog does.
- **Copy** copies the checked tracks between their markers into the **Destination Folder** as a job, whose progress
  shows at the bottom and which closing the dialog cancels, and lists the files under **Copied Files**. **OK** imports
  the copied files with `audioFile.import`, each onto a new track at the project cursor, as one undo step. Cancel
  imports nothing and leaves the copied files where they are.

## Drives

`cd::Drive` (`src/platform/cd/drive.h`) is a drive with an audio CD: its audio tracks (number, first sector and
length; data tracks are left out) and their sectors, each 1/75 s of 44.1 kHz 16-bit stereo audio, read as they are.
`cd::drives` lists the OS's drives: drive letters of CD drives on Windows (`IOCTL_CDROM_READ_TOC`,
`IOCTL_CDROM_RAW_READ`), `/dev/sr*` on Linux (`CDROMREADTOCENTRY`, `CDROMREADAUDIO`), none on macOS yet. The device
is opened for each call, so a disc changed in between is read anew. `cd::audioTracks` turns the table of contents
of both into tracks: a track runs to the next entry, but an audio track that a data track follows ends 11400 sectors
before it, since on an enhanced CD the data track lies in a second session after the lead-out, lead-in and pregap
between them. Tests give the engine a fake drive with `Engine::setCdDrives`.

With the table of contents the drives read the disc's CD-Text (`IOCTL_CDROM_READ_TOC_EX`, `CDROM_SEND_PACKET`), and
`cd::cdTextTitles` finds the tracks' titles in it: those of the disc's first language, Latin-1 as UTF-8, and none in
two-byte Japanese characters. `eject` opens the tray (`IOCTL_STORAGE_EJECT_MEDIA`, `CDROMEJECT`), and `setSpeed` limits
how fast the drive reads (`IOCTL_CDROM_SET_SPEED`, `CDROM_SELECT_SPEED`); a drive that can't change its speed reads on
as it does. None of these three has been tried with a real drive yet.

## Commands

`src/engine/media/audiocd.cpp`:

- `audioCd.drives` lists the drives by id (`D:`, `/dev/sr0`): the dialog's Drive pop-up. `folder` is the default
  destination folder.
- `audioCd.eject` opens a drive.
- `audioCd.tracks` lists the audio tracks of the disc in a drive, by number with their length in sample frames at
  44.1 kHz: the dialog's #, Length and, at 4 bytes a frame, Size columns; `name` is the CD-Text title as a file name.
- `audioCd.import` takes the tracks to copy (the Copy column), each with `start` and `end` in sample frames from the
  track's start (Copy Start and Copy End, default the whole track) and a `name` (the CD Track column, default the title,
  else `Track` and its two-digit number), and `folder` (Destination Folder, default the project's media folder, or for a
  project without a file the folder its recordings go to, as for imported MP3 files, [file-import.md](file-import.md)).
  A job reads them into 16-bit stereo WAV files at 44.1 kHz, the CD's own format, named after them or a free name after
  it, then imports the files with `audioFile.import` at `position`, each on a new track named after it, or with
  `clipsOnly` into the pool only: one undo step, "Import audio files". The command returns the job at once; its result
  is `audioFile.import`'s with the files written. A read that fails, `job.cancel` or a failed import removes the files
  the job wrote. Reading is slow I/O, so it runs on the job's thread, as copying media does.
- `copyOnly` only writes the files, as the dialog's Copy does, and `speed` is the most the drive reads at, as a multiple
  of the disc's playback speed (0, the default: as fast as it can). When the job ends, however it does, the drive goes
  back to as fast as it can.
- `audition.start` with `cd` (a `drive` and a `track`) plays a track from the disc ([audition.md](audition.md)): its
  disk stream reads the drive through an `AudioFileReader` of the track, and sectors that can't be read are silent.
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

Drives on macOS; track names from an online database; CD-Text in two-byte characters.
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
refused. It also copies without importing, at a speed that the drive leaves again when the job is done, cancelled or
failed, finds the titles in CD-Text packs, opens the drive with `audioCd.eject`, and plays a section of a track with
`audition.start`, bit for bit at 44.1 kHz and in the right place in a project at 48 kHz.
`tests/audiocd_ui_tests.cpp` drives the dialog with a fake drive: names, markers, the four playback buttons, Default
Name and the tracks it leaves alone, the one read of the disc when it opens, Copy and OK at the project cursor, the
folder dialog, Speed and Secure Mode, a read that fails, Eject CD and Read Disc, and its text in pseudo mode.
