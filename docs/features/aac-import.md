# AAC import

`AudioFileReader` (`src/engine/audiofile`) reads AAC audio (#1872, reference manual p. 360 for the formats the import
takes): in M4A and MP4 containers (`.m4a`, `.mp4`, and `.aac` files that are one) and as raw ADTS streams (`.aac`). Like
the other formats it is recognized by content, whatever the file is called, and import, `media.add` and the disk
streams read it through the same reader. `AudioFileInfo::format` is `Aac`, the samples are 32-bit float, and the speakers
come from the stream's channel positions (mono is the center, stereo left and right, the rest as far as the stream
names them).

## Import

`audioFile.import` converts AAC files the way it does MP3 and Ogg Vorbis files ([file-import.md](file-import.md)):
always, whatever the options say, into a 32-bit float WAV file at the file's own sample rate in the media folder (or the
folder recordings go to, in a project without one), and the media, clip and event use that file. The clip and the track
keep the name of the file imported. `convert` and `splitChannels` apply to the decoded signal. Every file chooser for
audio (File > Import > Audio File, the pool's Import Medium, the sampler's Import Audio File, the drum machine's Load
Sample and the metronome setup's sound chooser) lists `m4a`, `aac` and `mp4` files, and dropping them from the OS's file manager works as for the other formats, since the extension does not matter.

## The decoder

The decoder is FAAD2 (`ext/faad2`, GPL-2.0-or-later, [third-party.md](../third-party.md)), built as the library
`gnubase-faad2` in its default float configuration: AAC-LC, Main, LTP, SBR and parametric stereo, so HE-AAC and HE-AACv2
files decode too. The operating systems' own decoders were considered and left out: there is none on Linux, and the
three platforms' decoders would give three different signals, while a project must render bit-identically everywhere
(architecture rule 6). FAAD2 is plain C, with no dependencies.

The container is read by GNUbase (`aacreader.cpp`), as FAAD2 only decodes blocks. For an M4A or MP4 file that is the
movie box (`moov`): the first audio track's sample entry, whose `esds` box holds the decoder's configuration, and its
sample tables (`stsz`, `stsc`, `stco`/`co64`), which give each block's place in the file. The box is read into memory
when the file is opened, the blocks are read and decoded one at a time. An ADTS stream is scanned once for its frame
headers, after an ID3v2 tag if there is one, and stops before an APEv2 tag and ID3v1 tag at the end of the file when
taggers wrote them there.

## Gapless

An encoder starts with some frames of priming (1024 for the common encoders, more for HE-AAC) and pads the end to a
whole block. The reader removes both, so a loop stays a loop and a file has the length it was made with. In this
order, the first that the file has:

1. **iTunSMPB**, iTunes' gapless tag in the metadata: the encoder delay and the number of frames of audio, both exact.
   Its `meta` box is read as an ISO full box (four bytes of version and flags) and as QuickTime's shorter layout, and
   a damaged or unreadable tag is ignored so that the next source decides.
2. **The edit list** (`elst`): its first piece of audio, from where it starts in the media (exact) for as long as it
   plays. That length is in the movie's time scale, which is often milliseconds, so it is exact to a millisecond at
   best, and to the sample for the usual quarter-second and whole-second lengths that divide evenly. Empty edits before
   it, which delay the start, are not applied.
3. **Neither**: the blocks as they are, but at the length the time-to-sample table (`stts`) gives, which ends at a short
   last block.

An ADTS stream carries none of this: it decodes to all its blocks.

## Seeking and damaged files

A seek starts a new decoder four blocks before the frame and drops what it decodes up to there, as the overlap of the
transform and SBR's filter banks need blocks before to be exact; the result is the signal a sequential read gives.

Files that are cut off or not what they say fail to open with an `AudioFileError` that says why: no movie box (an M4A
file whose end is missing, as an interrupted download), tables that reach beyond the file or beyond their box, a track
that is not AAC (such as ALAC), an ADTS stream cut in the middle of a frame or with a damaged frame header, and a first
block that does not decode. Damage inside a block's data is not found when the file is opened, as that would take a
decode of the whole file: the block decodes to silence, the rest of the file as it is, and the length stays. ponytail:
fail the read instead when the readers learn to report errors in the middle of a file.

Not read: ADIF and LATM streams, ADTS frames with several raw data blocks, ALAC and other codecs in M4A files, and the
sample description version 2 of old QuickTime files.

## Tests

`tests/aacreader_tests.cpp` decodes small fixtures in `tests/data` (mono and stereo, 44.1 and 48 kHz, M4A and ADTS) and
compares them with the output of a reference decoder (the `.wav` files next to them, 16-bit) within a tolerance, checks
the lengths (a quarter second is 11025 and 12000 frames, with and without an edit list or tag), seeking against a
sequential read, cut off and damaged files (including a `co64` offset near 2^64 and an out-of-range iTunSMPB length), an
unreadable or QuickTime-style tag falling back to the edit list, and an ADTS stream with APEv2 and ID3v1 tags appended.
Their encoding is in the comment at the top of the test file.
`tests/audioimport_tests.cpp` imports an M4A and an ADTS file.
