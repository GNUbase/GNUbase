# AAC import

`AudioFileReader` (`src/engine/audiofile`) reads AAC audio (#1872, reference manual p. 360 for the formats the import
takes): in M4A and MP4 containers (`.m4a`, `.mp4`, and `.aac` files that are one) and as raw ADTS streams (`.aac`). Like
the other formats it is recognized by content, whatever the file is called, and import, `media.add` and the disk
streams read it through the same reader. `AudioFileInfo::format` is `Aac`, the samples are 32-bit float, and the speakers
come from the stream (mono is the center, stereo left and right, more as below).

## Surround

Surround channels come in WAVE's order (#3117, [file-import.md](file-import.md)). Where the stream says their speakers:

- **A channel configuration** from 1 to 7 stores them from the center on, such as C L R Ls Rs LFE for 5.1. 7 is taken as
  FAAD2 does, for 7.1 with side and rear speakers, as FFmpeg's encoder writes it, though the standard has the second pair
  in front. FAAD2 doesn't take the later ones, such as 11 and 12.
- **A program config element** (PCE) lists single and paired elements in front, at the sides, in the back and for LFE,
  for every other layout. FAAD2 tells only how many channels each group has and guesses the rest, so
  `src/engine/audiofile/aacchannels.cpp` reads the PCE itself, from the M4A file's decoder configuration or the first
  block of an ADTS stream. The standard lists the front from the center outwards and the back towards the center.
  FFmpeg's encoder up to 8.1 doesn't: it stores WAVE's order, cut into elements so that LFE is a single side element and
  the front pair comes before C (5.1(side), the layout of audio decoded from AC-3, is such a file). A front pair before
  a front single tells these files, and their channels stay as they are stored.

Some of FFmpeg's layouts have the same elements (6.1, 6.1(back) and 6.1(front); 7.0 and 7.0(front); 7.1 with a PCE,
7.1(wide) and 7.1(wide-side)): their order is right, but `channelSpeakers` is absent, so `clip.statistics` weights them
as the default format of their channel count. The same goes for a PCE that is damaged or lists something else, such as
height speakers or, in an ADTS stream, elements that aren't in the order of their tags: the channels keep the stored
order. FAAD2 loses the center of a file whose center and LFE elements have the same tag unless the center comes first
(FFmpeg's 3.1), so there it gets the decoder configuration without the PCE.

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
(architecture rule 6). FAAD2 is plain C, with no dependencies. Its parametric stereo puts less of the stereo image back
than some other decoders do.

The container is read by GNUbase (`aacreader.cpp`), as FAAD2 only decodes blocks. For an M4A or MP4 file that is the
movie box (`moov`): the first audio track's sample entry, whose `esds` box holds the decoder's configuration, and its
sample tables (`stsz`, `stsc`, `stco`/`co64`), which give each block's place in the file. The box is read into memory
when the file is opened, the blocks are read and decoded one at a time. In a fragmented MP4 file (#2864), as written
for DASH and by browser recorders, the movie box's tables are empty and each movie fragment (`moof`) lists its own
blocks (`tfhd`, `trun`, with the defaults of `trex`); all of them are read when the file is opened. An ADTS stream is
scanned once for its frame headers, after an ID3v2 tag if there is one, and stops before an APEv2 tag and ID3v1 tag at
the end of the file when taggers wrote them there.

## Gapless

An encoder starts with some frames of priming (1024 for the common encoders, more for HE-AAC) and pads the end to a
whole block. The reader removes both, so a loop stays a loop and a file has the length it was made with. In this
order, the first that the file has:

1. **iTunSMPB**, iTunes' gapless tag in the metadata: the encoder delay and the number of frames of audio, both exact.
   For HE-AAC iTunes counts them in frames of the core, half the output rate; the tag's delay, padding and length then
   add up to half of what the file's blocks hold, which is how the reader tells. Such a tag leaves out the 481 core
   frames (962 output frames) by which the SBR decoder delays its output, so the reader adds them. A tag in output
   frames and an edit list are taken to include them.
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

What a block decodes to depends on what its decoder decoded before: the noise generators of noise substitution (PNS)
and SBR run on, and SBR's settings come in a header only every so often. The reader therefore starts a new decoder on a
fixed grid of 256 blocks, after decoding the blocks before it unheard: 32 with SBR, so that a header is among them,
else 4, for the overlap of the transform. Reading on and seeking both do this, so a seek gives bit for bit the signal a
sequential read gives. A seek decodes at most 288 blocks before it reads. AAC Main and LTP (and LD, which can use LTP)
predict a block from all the output before it, so their decoder is never started anew in the middle: a seek decodes from
the start of the file, which is slow in a long one.

Files that are cut off or not what they say fail to open with an `AudioFileError` that says why: no movie box (an M4A
file whose end is missing, as an interrupted download), tables that reach beyond the file or beyond their box, a track
that is neither AAC nor the PCM or MP3 of video files (such as ALAC), an ADTS stream cut in the middle of a frame or
with a damaged frame header, and a first block that does not decode. Damage inside a block's data is not found when the
file is opened, as that would take a decode of the whole file: the block decodes to silence, the rest of the file as it
is, and the length stays. A block that can't be read any more, as when a network drive drops out, plays as silence too,
but the reader tells of it (`AudioFileReader::padded`), so that an offline render fails with the file's name (#3195).

Not read: fragments that continue another track's data instead of saying where theirs is, ADIF and LATM streams, ADTS
frames with several raw data blocks, ALAC and other codecs in M4A files, and AAC with the sample description version 2
of QuickTime files, which is read for PCM only ([file-import.md](file-import.md)).

## Tests

`tests/aacreader_tests.cpp` decodes small fixtures in `tests/data` (mono and stereo, 44.1 and 48 kHz, M4A, fragmented
MP4 and ADTS; HE-AAC and HE-AACv2) and compares them with the output of a reference decoder (the `.wav` files next to
them, 16-bit) within a tolerance, checks the lengths (a quarter second is 11025 and 12000 frames, with and without an
edit list or tag), seeking against a sequential read across the grid, cut off and damaged files (including a `co64`
offset near 2^64 and an out-of-range iTunSMPB length), an unreadable or QuickTime-style tag falling back to the edit
list, an ADTS stream with APEv2 and ID3v1 tags appended, and what a stream tells of a file that is cut off or damaged
while it is open (#3195). Their encoding is in the comment at the top of the test
file. It also reads 3.1, 5.0, 5.1 and 7.1 files with a level of its own on each speaker, with and without a program config
element, which come in WAVE's order, also after a seek, and checks the speakers of such elements in the standard's order,
FFmpeg's and others, and damaged ones (#3117). `tests/audioimport_tests.cpp` imports an M4A and an ADTS file.
