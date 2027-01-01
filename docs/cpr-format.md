# The `.cpr` project container

Notes from reverse-engineering the reference application's project file, written to be enough to **read** such a file
without the vendor's tools. Everything below was derived from the project files themselves and cross-checked against an
open-format export of one of them; nothing is taken from a specification, because there is none.

Repo naming rules forbid the vendor's and product's names in our files (see [CLAUDE.md](../CLAUDE.md), "Source of truth
and naming"), so this document says "the reference" and "the reference application". The format's own string payloads
do contain those names; they are elided here and marked as such.

## What was used

3,028 project files: every project on disk together with all of its `.bak` generations, written between 2004 and 2026
by thirteen releases of the reference application, covering all three generations of the format, both containers and
both platforms. Ten of them are zero bytes long and hold nothing, and 23 more are saves that broke off mid-write
(section 9), which leaves 2,995 complete files. Everything below says which of these a number was measured on. Eight of
them are the demo projects the vendor ships with, one each for 12 through 16, which are the widest spread of files
written by somebody else's machine that can be had without asking anyone.

The table counts the 3,018 files whose container walks; the 23 damaged ones are included in it because their version
block is intact and reads normally.

| generation | application version | files | container | build | build date |
|---|---|---|---|---|---|
| oldest | 2.2.0 | 124 | `RIFF`, 32-bit | 220 | Apr 13 2004 |
| oldest | 3.0.2 | 207 | `RIFF`, 32-bit | 230 | Mar 30 2005 |
| oldest | 3.1.1 | 502 | `RIFF`, 32-bit | 230 | Oct 13 2005 |
| middle | 5.1.0 | 1,000 | `RIFF`, 32-bit | 400 | May 27 2009 |
| middle | 5.5.0 | 194 | `RIFF`, 32-bit | 400 | Jun  2 2010 |
| middle | 11.0.30 | 187 | `RIFF`, 32-bit | 400 | Jun 17 2021 |
| middle | 11.0.41 | 200 | `RIFF`, 32-bit | 400 | Sep 27 2021 |
| middle | 12.0.0 | 2 | `RIFF`, 32-bit | 400 | Feb 10 2022 |
| middle | 12.0.52 | 2 | `RIFF`, 32-bit | 400 | Nov 24 2022 |
| newest | 13.0.0 | 1 | `RIFF`, 32-bit | 400 | Jul 26 2023 |
| newest | 14.0.5 | 79 | `RIFF`, 32-bit | 400 | Oct 24 2024 |
| newest | 14.0.5 | 516 | `RIF2`, 64-bit | 400 | Oct 28 2024 |
| newest | 15.0.0 | 3 | `RIFF`, 32-bit | 400 | Sep 16 2025 |
| newest | 16.0.5 | 1 | `RIFF`, 32-bit | 400 | Oct  9 2026 |

2,502 files are 32-bit and 516 are 64-bit. The generations are not a matter of taste: 2.x/3.x and 5.x differ in
section list, section order, version block and string encoding; 11+ adds a section on top of that; only 14 writes the
64-bit container (see "Version differences").

The eight demo files were written on macOS, which is what the platform field is for: they say `MAC64 LE` where the
others say `WIN32` or `WIN64`, and their build date is that platform's, which differs by a few days from the Windows
build of the same release (14.0.5: Oct 24 2024 against Oct 28 2024). Nothing else about them differs, down to the
container, which is 32-bit `RIFF` in all eight.

The container walk and the `PAppVersion` block were checked on all 3,010 readable files; the object record chain was
checked to consume every section of every one of them exactly (the 23 exceptions are damaged files, see section 9);
the MIDI event stream byte-exactly on 227 parts from a 30-file sample per release — 17,247 events in total, 215 of the
227 parts matching to the byte — plus the first part of every demo project, 12 through 16.

One project on disk exists twice: saved once in the closed format and once in DAWproject (an open, XML-based
format). It is called *the paired sample* below, and its DAWproject save is ground truth for *meaning*: track order,
names, tempo, time signature, note positions, fader levels, audio file names. Every value quoted as "verified" below
was read out of both files and compared; values that only exist in one of the two files carry their own evidence.

Unless stated otherwise, offsets are file offsets in the paired sample's `.cpr` (4,790,788 bytes, 14.0.5, 64-bit).
Where a statement was also checked on the older files, it says so.

## 1. Shape of the whole thing

A `.cpr` file is

```
container:  4-byte magic, payload size (32 or 64 bits wide, see "Variants"), 4-byte kind, then a flat list of chunks
per section: one ROOT chunk (which object class anchors this section) + one ARCH chunk (that object as a graph)
```

There is no compression, no encryption and no checksum. Everything numeric is big-endian, matching the 1990s
interchange-format tradition the container imitates. The object graph inside an `ARCH` chunk refers to other objects by
**byte offset**, which is the single most important property of the format: an object's identity is its position, so a
file cannot be edited in place without rewriting every offset behind the edit, and objects cannot be reordered.

## 2. Container layer

```
64-bit ("RIF2")                32-bit ("RIFF")
0x00  "RIF2"                   "RIFF"                4 bytes, magic
0x04  u64 payload size         u32 payload size      4,790,772 = 0x4919F4 = file size - 16 (64-bit case)
0x0C  "NUND"                   0x08 "NUND"           4 bytes, kind of payload (project document)
0x10  chunk list               0x0C chunk list       until start + payload size = end of file
```

Each chunk, with the size width of the container:

```
4 ASCII bytes                   "ROOT" or "ARCH"
u64 / u32 size                  payload length, header excluded
payload                         exactly `size` bytes, no padding, no alignment
```

Every one of the 3,010 readable samples walks through its chunk list and lands exactly on the last byte of the file:
2,494 32-bit and 516 64-bit files, zero mismatches. Files written by 11 and later (either container) have the same 14
chunks in the same order; 5.x files have 12 (they lack `ComputerGuid`, see "Version differences"):

| # | ROOT name | class anchoring the section | that ROOT chunk's payload, in the paired sample |
|---|-----------|-----------------------------|---------------|
| 1 | `Version` | `PAppVersion` | 26 bytes at 0x000010 |
| 2 | `Arrangement1` | `PArrangement` | 32 bytes at 0x0000CC |
| 3 | `ComputerGuid` | `CmString` | 28 bytes at 0x47C54A |
| 4 | `Devices` | `FAttributes` | 26 bytes at 0x47C5D9 |
| 5 | `WindowLayouts` | `UWindowLayout` | 34 bytes at 0x48B3B1 |
| 6 | `ProjectLayouts` | `FAttributes` | 33 bytes at 0x48E396 |
| 7 | `Metadata` | `StMedia::PAttributes` | 36 bytes at 0x4914DD |

A `ROOT` payload is a list of length-prefixed strings with nothing between them. In practice there are always exactly
two: the section's logical name and the class name of the object its `ARCH` payload starts with. For the first section
of the paired sample, at 0x1C:

```
00 00 00 07 "Version"      00 00 00 0B "PAppVersion"
```

The `ARCH` sizes for the same file, in order: 0x8A (138), 0x47C446 (4,703,302), 0x5B (91), 0xEDA6 (60,838), 0x2FAB
(12,203), 0x310E (12,558), 0x4EB (1,259). The arrangement section holds almost the entire project; everything else is
settings, layouts, media attributes and drum-map/automation scaffolding.

A chunk size of **0** is the one thing that breaks the rule above: it does not mean an empty chunk but "this
chunk runs to the end of the file". 23 files use it for their last chunk, all of them saves that broke off mid-write
(section 9). A reader that takes 0 as a length steps into the payload and desynchronises; use the remaining file
length instead.

### The 32-bit variant

Files written by 5.x, 11.x and 12.x, and some written by 14.x, start with `RIFF` and use 32-bit sizes and 4-byte object
tags (`0xFFFFFFFF` / `0xFFFFFFFE` / `0x80000000 | offset`) instead of 64-bit ones. The structure is otherwise
identical, and all 2,494 `RIFF` samples in the corpus walk exactly: the container's payload size and the chunk sizes
are `u32`, the header is 12 bytes instead of 16, and nothing else about the container changes.

Verified on a 5.1.0 file (119,101 bytes; the vendor's product name is elided):

```
000000  52 49 46 46  00 01 d1 31                     "RIFF", u32 payload = 119,089  (= file size - 12)
000008  4e 55 4e 44                                    "NUND"
00000c  52 4f 4f 54  00 00 00 1a                       ROOT, u32 size 26
000014  00 00 00 07 "Version"   00 00 00 0b "PAppVersion"
00002e  41 52 43 48  00 00 00 7d                       ARCH, u32 size 125
000036  ff ff ff fe                                    -2, base class declaration (4 bytes)
00003a  00 00 00 09 "CmObject\0"   00 00               9 bytes, then version 0
000049  ff ff ff ff                                    -1, class definition + first instance
00004d  00 00 00 0c "PAppVersion\0"   00 02            12 bytes, version 2
00005f  00 00 00 50                                    u32 body length 80
000063  ...                                            body, same eight fields as the 64-bit case
```

So the widths to branch on are: object tag 4 vs 8 bytes, name length always `u32`, class version always `u16`, body
length 4 vs 8 bytes, offset in a reference tag 31 vs 63 bits.

### Version differences

Only what the files themselves show; counts are from the corpus above.

| | 2.x / 3.x | 5.1 / 5.5 | 11.0 / 12.0 | 13.0 | 14.0.5 | 15.0 / 16.0.5 |
|---|---|---|---|---|---|---|
| container | `RIFF` only | `RIFF` only | `RIFF` only | `RIFF` only | 516 `RIF2` + 79 `RIFF` | `RIFF` only |
| sections | 4 in 2.2.0, 5 from 3.0.2; `Arrangement1` first, `Version` last | 6, `Version` first | 7 | 7 | 7 | 8 in 15.0.0, 7 in 16.0.5 |
| `Devices` anchor class | `FMemoryStream` | `FAttributes` | `FAttributes` | `FAttributes` | `FAttributes` | `FAttributes` |
| `PAppVersion` body | 4 fields, 52 bytes | 8 fields, 80 bytes | 8 fields | 8 fields | 8 fields | 8 fields |
| platform / encoding / locale | not recorded | `WIN32`, `UTF-8`, `de` (one file `us`) | `WIN64`, `UTF-8`, `us` | `MAC64 LE`, `UTF-8`, `us` | `WIN64`, `UTF-8`, `us` | `MAC64 LE`, `UTF-8`, `us` |
| build number | 220, then 230 | 400 | 400 | 400 | 400 | 400 |
| `EF BB BF` after a string's NUL | never (0 of 833 files) | yes, every file | yes | yes | yes | yes |
| `MMidiPart` header | 16 bytes | 16 bytes | 16 bytes | 16 bytes | 24 in `RIF2`, 16 in `RIFF` | 16 bytes (both files are `RIFF`) |
| fader level | not in the arrangement; the mixer sits inside the `Devices` blob, no `AnchorValue` anywhere | only in `Volume.Value`, `AnchorValue` always 0.0 | `AnchorValue` dB from 11 on | `AnchorValue` dB | `AnchorValue` dB | `AnchorValue` dB |
| classes only this generation has (files) | `FStream`, `FMemoryStream`, `GModel` (833 of 833 each), `PMultiPort` (675), `FShared` (331), `AOperator`/`AOpFreezePlayer`/`VSTBus` (45) | `MTimeScaleTrack` (132) | `MTrackVariation`(Collection) (389), `EditorTrackListConfigurations` (378, gone again in 14), `ElastiquePreset` (232) | — | `VolumeCurveDataNode` (556), `ConfigurationsManager` (542), `MParamEventCurveRationalBezier` (355, from 11 on) | score and play-order classes from 15 (`MScoreEvent`, `GlobalScoreSymbolsTrack`, `ScGlobalPart`, `ScMeasureTrack`, `MPlayRangeEvent`, `MPlayRangeListItem`, `MPlayRangeTrackEvent`, `MPlayOrderList`, `PatternEditorProjectData`), from 16 `ProjectLyricsSettings`, `SoloManager`, `SpectralTimeStretching::Preset`, `VstInstrumentMidiChannel` |

The eighth section of 15.0.0 is `Previewdata`, anchored by `StMedia::PAttributes` like `Metadata`, and it is large —
882,429 bytes in one of its autosaves, next to a 10 MB arrangement. 16.0.5 does not have it, so it is a per-project
section like its neighbours rather than a property of a generation, and a reader must take whatever sequence of
sections it finds instead of a fixed list. Ours does: it pairs every `ROOT` chunk with the `ARCH` chunk behind it and
never looks at the names to decide what a section is.

A word on classes that the earlier, smaller corpus made look generation-specific: `MHitPointEvent` and
`MFadeIn`/`MFadeOut` occur in every generation, just rarely before 11 (14 and 7 of the 833 pre-5 files, 97 and 227 of
the 1,194 5.x files) — they need audio material in the project, so a MIDI-only project has none. `ScTrackID`,
`Xmarker` and `MLayout`, likewise, are in 615 of the 833 pre-5 files.

The container is **not** a function of the application version: 79 files written by 14.0.5 are still `RIFF`, while a
651 KB project in the same folder is `RIF2`. It is a per-file property that the file itself does not record (there is
no "written as" field; the version block names the writer, not the container), so a reader must accept both and a
corpus has to be tested against both.

#### The oldest generation (2.2.0, 3.0.2, 3.1.1) — 833 files, 2004 to 2005

These files are from before the arrangement was reshaped, and a reader written for 5.x will mis-handle them in four
places. Everything else is unchanged, which is what makes them cheap to support.

- **Section list and order.** `Arrangement1` comes first and `Version` last; 5.x reversed that. 2.2.0 has four
  sections (`Arrangement1`, `Devices`, `WindowLayouts`, `Version`); 3.0.2 and 3.1.1 add `ProjectLayouts`. There is no
  `Metadata` section (it arrives with 5.x) and no `ComputerGuid` (11+). Verified as exactly four distinct sets across
  all 3,010 readable files: `Version` first with 6 or 7 sections, and `Arrangement1` first with 4 or 5 (23 broken files
  hold 2, see section 9).
- **Version block.** 52 bytes with four fields: application name, version string, build date, `u32` build. The
  platform, encoding and locale fields of the 8-field form do not exist yet.
- **`Devices` is an opaque stream.** Its section is anchored by `FMemoryStream` instead of `FAttributes`: a serialized
  blob with its own internal framing: 215,451 bytes of a 607,232-byte 2.2.0 project in one sample, a third of the
  file next to the 389,691-byte arrangement. The strings `Mixer`, `Device Root`, `VST Mixer` and `Channels` are
  readable inside it, but the attribute grammar of section 4 is not, and `AnchorValue` does not occur in any of the
  833 files — so mixer state from this generation is *not* covered by the layouts in section 5.
- **No BOM.** String encoding is identical (`u32` length including the NUL) but the `EF BB BF` marker never appears: 0
  occurrences in the 833 files, against at least one in every 5.x and later file. A reader that strips the BOM
  unconditionally is fine; one that requires it is not.
- **Base classes.** `GDocument` is the section root in every generation, but the pre-5 files stack their own bases on
  top: `FStream`/`FMemoryStream` under `Devices`, `GModel` under `PArrangement`, `FShared` under some classes.

What is *identical* matters more than what differs:

- The record grammar of section 3 — tag, `u32` name length, `u16` class version, 4-byte body length, offsets relative
  to the `ARCH` payload — byte for byte. The flat record chain consumes every section of all 833 files exactly.
- The 16-byte `MListNode` / `MMidiPart` header, the `u8` declaration count and its absence in empty parts, and the
  event record with its per-status tails. Measured: 25 parts and 2,666 events in 2.2.0 files, 30 parts and 2,496
  events in 3.1.1, 23 of 25 parts in 3.0.2, all to the exact byte except the two known exceptions of section 9.
- The fixed tables of section 5: tempo points and time signatures decode with the same structs. A 3.0.2 project reads
  24 tempo points, the second at 96,000 ticks = 200 beats at 126 BPM = 95.238096 s, and three signatures at ticks 0,
  524160 and 558720 — internally consistent, so the entry layout has not changed since 2004.

## 3. Object layer (`ARCH`)

An `ARCH` payload is a sequence of *object records*. Every record starts with a tag: 8 bytes in the 64-bit
container, 4 in the 32-bit one.

| tag (64-bit / 32-bit) | meaning | record layout |
|-----|---------|---------------|
| `FF..FF` / `FF FF FF FF` (-1) | class used for the first time: definition *and* first instance | tag, `u32 nameLen`, name (`nameLen` bytes incl. NUL), `u16 version`, body length (8 / 4 bytes), body |
| `FF..FE` / `FF FF FF FE` (-2) | base (abstract) class declaration | tag, `u32 nameLen`, name, `u16 version` |
| `80 00 … \| off` / `80 00 00 00 \| off` | instance of the class whose -1/-2 record began at `off` | tag, body length (8 / 4 bytes), body |

Only the tag width, the body-length width and the width of `off` differ between the variants; name length and class
version are always `u32` and `u16`. Both variants parse with the same code path — the parser used here branches on the
magic alone, and it reconstructed the tree of files from every version group.

The chain was checked the other way round too: walking each section's records top to bottom lands exactly on the
section's last byte in every section of all 3,010 readable files, from 2.2.0 to 14.0.5 and in both containers. That is
what makes the grammar above trustworthy rather than plausible — a single wrong field width anywhere would drift.

`off` is **relative to the start of the same `ARCH` payload**. Verified on the audio-clip path in the paired sample: a
later record's `OrigPath` field holds `0x800000000001A549`; the `FNPath` definition record starts at 0x1A64D, and
0x104 (start of that `ARCH` payload) + 0x1A549 = 0x1A64D.

Consequences that matter for a reader:

- Class names are ASCII and unique per `ARCH` payload; the registry is per section.
- A definition record also carries data: its body is the first instance. The format is therefore self-registering;
  there is no separate schema table.
- A body is a mix of the class's own fields and nested object records. Nested records are found by scanning the body
  for tags; the parent's fields are whatever lies between them. Removing all child records leaves exactly the parent's
  scalar fields, in class-defined order.
- `bodyLen` is what makes the format tractable: a reader can skip any object it does not understand, including a
  4 MB plugin state blob, in one step. A heuristically-found record is only trustworthy if `body` + `bodyLen` fits
  inside the parent's body and the parent's remaining bytes still parse.
- Empty bodies are normal: event classes are declared inside a MIDI part with `bodyLen == 0` (`MMidiNote`,
  `MMidiController`, `MMidiSysex`, ...) and the actual events follow as raw structs, not as objects.

### A complete small section

`ComputerGuid`, `ARCH` payload 0x47C57E .. 0x47C5D8 (91 bytes), every byte accounted for:

```
47C57E  FF..FE   -2, base class declaration
47C586  00 00 00 09   9 bytes
47C58A  "CmObject\0"
47C593  00 00    version 0
47C595  FF..FF   -1, class definition + first instance
47C59D  00 00 00 09   9 bytes
47C5A1  "CmString\0"
47C5AA  00 00    version 0
47C5AC  00 00 00 00 00 00 00 25   body length 37
47C5B4  00 00 00 21   33 bytes: the computer GUID as text + NUL
47C5B8  ⟨32 hex characters⟩    the machine's GUID, redacted here
```

### Scale

The paired sample's arrangement section: 6,782 object records that the tolerant walk below accepts — 393 class
definitions plus 6,389 instances of classes defined earlier — and 104 distinct class names. A stricter parse that
requires every body to end exactly on a sibling boundary finds 34 fewer: field-name strings in dense blobs that happen
to look like class definitions. The other sections are tiny by comparison: 22 records in `Devices`, 2 in
`WindowLayouts`, 2 in `ProjectLayouts`, 1 each elsewhere. Most frequent classes: `MHitPointEvent` (2,507 — audio
analysis hit points), `MMidiPartEvent` (2,223 — one per part), `DynamicsParam` and `PSNAParamSelectionEntry` (300
each), `NodePath` (211), `MParamEvent` (133 — automation points), `PDrumMapEntry` (128), `MMidiPart` (91),
`MAutomationTrackEvent` (68), `MListNode` (33), `MTrackVariationCollection` (33), `MInstrumentTrackEvent` (30). Record
counts and byte sizes are the honest measure of how much of a project is *not* musical data.

## 4. Primitive encodings

**Strings.** `u32 length` followed by that many bytes; the length **includes** a terminating NUL. Text is UTF-8. When
the writer wants to say "this is really UTF-8", the NUL is followed by a UTF-8 BOM *after* the terminator, i.e. the
stored bytes are `text`, `00`, `EF BB BF` (the name here is a stand-in; object names from the samples are not
quoted in this document):

```
00 00 00 06  53 6E 61 72 65 00 EF BB BF     a 5-byte name in an MListNode
len 6        "Snare"        NUL  BOM
```

A length of 0 is a legal empty string (four zero bytes, no payload). Names in object records (`MMidiPart` parts,
`FNPath` paths, attribute names) use the same encoding.

The BOM is a generation marker more than a per-string decision: not one of the 833 pre-5 files contains `EF BB BF`,
while every file from 5.x on contains at least one (737 in a single 262 KB 5.1.0 project, which has thousands of
strings, so only some carry it). A reader should strip a trailing `EF BB BF` when present and must not require it.

The two write orders both occur. Up to 14.x the length counts the text and its NUL and the BOM follows: `00 00 00 06`
`"Snare" 00 EF BB BF`. 15.x sometimes counts the BOM as well — a 15.0.0 part reads `00 00 00 08` `"Lead"`
`00 EF BB BF`, 4 + 1 + 3 = 8 — so a reader strips a trailing BOM and a trailing NUL in either order rather than
assuming one layout.

**Numbers.** Big-endian. `u32` for counts and flags, `u64` for sizes and offsets, `f64` for positions, durations and
gains, `f32` for tempo. There is no field-level type tag: `u32 400` and `f64 400.0` look different by width only,
which is why a reader must know the class's field list. This is the format's central weakness and the reason a generic
dumper cannot fully decode a body it has no class knowledge for.

**Attribute records.** A subclass of structures (`FAttributes`, `StMedia::PAttributes`, mixer channel data) *is*
self-describing, because each entry carries its name and type:

```
u32 nameLen, name (incl. NUL), u16 type, value
  type 1: i64 / u64, 8 bytes        (booleans, ids, bit fields)
  type 4: f64,       8 bytes        (levels, positions, ratios)
  type 8: u32 len + string          (already NUL-terminated like above)
  type 2: nested group: u16 0x0006, u32 count, then `count` more attribute records
```

Verified body of a 41-byte `FAttributes` (complete, `count` included):

```
00 00 00 01                      1 attribute
00 00 00 17 "SyncToChannelSelection\0"
00 01                             type 1
00 00 00 00 00 00 00 00           false
```

Another, from a video/device attribute bag: `count 4`, then `Video_Url` type 8 with length 0, `Video_StereoMode` type 8
with length 0, `SendTrackingData` type 8, `LinkEnabled` type 8.

A group (`type 2`) carries its own count, so it nests; verified on the same `Volume` group in a 5.1, an 11.0 and a
14.0.5 file, which is byte-identical in all three apart from the values:

```
00 00 00 07 "Volume\0"   00 02       the group
00 06  00 00 00 02                    marker 0x0006, then 2 sub-records
00 00 00 06 "Value\0"      00 04  <f64>   fader travel
00 00 00 0c "AnchorValue\0" 00 04  <f64>   level in dB (0.0 in 5.x, see below)
```

**FourCC properties inside MIDI events.** Event records carry a property list of `4 raw bytes + u16 type + value`, with
the same type codes (`1` integer, `4` double, `8` string, `2` nested object). Observed on every note:
`GLFX` type 1 (0), `Pler` type 4 (0.0), `TDRH` type 4 (0.7857…), `VffO` type 4 (0.5), `adcn` type 1 (bit field).

**Count-prefixed tables.** Two positions are fixed-layout arrays of plain structs rather than objects: tempo points
(22 bytes each) and time-signature points (16 bytes each); see below.

## 5. Verified object layouts

Byte layouts below were parsed from the paired sample and, where a corresponding value exists in its DAWproject
export, compared with it.

### `PAppVersion` (Version section, v2) — 81 bytes from 5.x, 52 before

```
u32 len + string   application name (product name of the vendor — elided here by the naming rules)
u32 len + string   "Version 14.0.5"
u32 len + string   build date, e.g. "Oct 28 2024"
u32                build number, 400 in all 2,177 files from 5.x on
u32 len + string   platform: "WIN32", "WIN64" or "MAC64 LE"
u32 len + string   empty
u32 len + string   text encoding, "UTF-8"
u32 len + string   locale, "us"
```

81 bytes exactly, checked against the record's `bodyLen`. Same layout in all 2,177 files from 5.x on, so it is a
reliable way to identify a file's origin and version.

**The pre-5 form has four fields and is 52 bytes** (`2.2.0`, `3.0.2`, `3.1.1` — 833 files, all identical in shape):

```
u32 len + string   application name (elided)
u32 len + string   "Version 2.2.0" / "Version 3.0.2" / "Version 3.1.1"
u32 len + string   build date, e.g. "Apr 13 2004"
u32                build number: 220 (2.2.0), 230 (3.0.2 and 3.1.1)
```

There is nothing after the build number. So the version block is the cheapest place to tell the generations apart:
read the fourth field and see whether more length-prefixed fields follow before `bodyLen` runs out. The build number
identifies a release rather than a build — it is constant per release (220, 230, 400) and moves far less often than
the version string.

### `CmString` (ComputerGuid section, v0)

```
u32 len + string   the GUID as 32 uppercase hex characters
```

### `MTempoTrackEvent` (v3)

```
u32 count                      1 in most files
count × 22 bytes:
  f32  secondsPerBeat          0.4615384638… -> 130 BPM  (DAWproject: <Tempo value="130">)
  f64  time in seconds
  f64  position in ticks       480 PPQ, matches the second field at constant tempo
  u16  curve                   0 = step, 1 = ramp
f32 fixedTempoBpm              the inactive "fixed" tempo, 120.0 here
u16 modeFlag                   1 = the fixed tempo overrides the list
```

Across the samples the first tempo point decodes to 120.0, 130.0, 132.0 and 132.25 BPM, so the layout is right.

### `MSignatureTrackEvent` (v3)

```
u32 count
count × 16 bytes:
  u32 position in ticks
  u16 numerator
  u16 denominator
  8 bytes zero flags
```

First entry in the paired sample: tick 0, 4/4 — the DAWproject says `<TimeSignature numerator="4" denominator="4">`.

### `MListNode` — a list, of a track's events or of a project's tracks

A record body that is a list opens with a name and a u32 that says which kind of list it is:

```
u32 len + string   name (NUL + BOM form; 15.x counts the BOM towards the length)
u32 0              a part's event list ("MMidiPart"): the two document ids and the event count follow
u32 1              a track list ("MListNode"): a 1.0, a zero and the record count follow
```

A part's event list:

```
[u32 0][u64 A][u64 B][u32 eventCount]     (64-bit: 24 bytes)
[u32 0][u32 A][u32 B][u32 eventCount]     (32-bit: 16 bytes)
```

A track list:

```
[u32 1][f64 1.0][u32 0][u16 recordCount]  (18 bytes, the same in both containers)
```

Both forms are verified in every generation: a 2.2.0 file's track list reads `1`, `1.0`, `0`, `2`, and a 14.0.5 `RIF2`
one the same 18 bytes. `A` and `B` are identical for every part of one document — 610 and 879 in the paired sample, 523
and 752 in an 11.0 file — so they are document-level ids, and their width follows the container. An earlier version of
this document read the track list as a variant of the part header, with a u32 zero, ids and a u32 count; that was
wrong, and a reader that expects it cannot open a single track list.

The records of a track list are the project's top-level tracks: `MFolderTrack`, which holds a track list of its own and
a `MTrack`, or one of the track events (`MInstrumentTrackEvent`, `MMidiTrackEvent`, `MAudioTrackEvent`,
`MDrumTrackEvent`, `MDeviceTrackEvent`, ...), which hold the track's `MListNode` and its device object. Most are
instances of a class that an earlier record of the same payload defines, so a reader has to name them from their
`0x80…|offset` tag before it can tell a track from anything else. The conductor tracks (`MTempoTrackEvent`,
`MSignatureTrackEvent`, `MMarkerTrackEvent`) are records of the same list, which is how the arrangement reaches the
project's tempo and time signature.

**A track's body encloses its parts, and no body overlaps the next one.** Walked over the arrangement of the eight
demo projects and of these fixtures, in every generation from 2.2 to 16.0.5, not one of 39,453 pairs of sibling
records has a body that runs into the record after it; the bytes between two children are the parent's own fields,
which is why a class's fields appear on both sides of its children. A track list's records therefore delimit their
tracks exactly, and a part is inside the body of the track it sits on:

```
PArrangement/MRoot/MTrackList/MFolderTrack/MTrackList/MInstrumentTrackEvent/MMidiPartEvent
```

A folder track carries the `MTrackList` of the tracks in it, and each of those carries its own parts, so a part belongs
to the innermost track that encloses it — a folder track holds none. An 11.0 file has an exception: 2,547 of the 12,743
parts of the 360 files of that corpus are records of the track list itself, in runs between two tracks, and no track
encloses them (section 9). That is what `engine/cpr` reports: every part of
the arrangement, and for each track the parts it holds. An earlier version of this document claimed the opposite (that
the records of a folder's list run past its `bodyLen` by 15 %); that came from expecting the children to follow one
another without the parent's fields between them, and it is wrong.

### `MMidiPartEvent` (v2) — a MIDI part on the timeline

```
u16                0
f64                start in ticks     (480 PPQ)
f64                length in ticks
f64                offset into the part's own content, in ticks
child              MMidiPart
```

First part of one drum track: `0.0 / 1920.0 / 0.0`, i.e. bar 1, 4 beats long — the DAWproject's first clip of that
track has
`time 0` and `duration 1.846154` s, and 1.846154 s × 130/60 = 4 beats. Ticks, not seconds, are what the file stores.

Same layout in 5.1: the first four parts of a 5.1 project read `0 / 7680`, `7680 / 7680`, `15360 / 7680`,
`23040 / 9600` — 16- and 20-beat parts on a 480 PPQ grid.

### `MMidiPart` (v2) — the notes themselves

```
u32 len + string   part name (NUL + BOM form)
header             [u32 0][u64 A][u64 B][u32 eventCount]     (64-bit: 24 bytes)
                   [u32 0][u32 A][u32 B][u32 eventCount]     (32-bit: 16 bytes)
u8                 number of -1 class definitions that follow (base declarations are not counted)
class declarations -2/-1 records with bodyLen 0: MMidiEvent, MMidiNote, MMidiPolyPressure, MMidiAfterTouch,
                   MMidiProgramChange, MMidiController, MMidiPitchBend, MMidiSysex
eventCount × event record
```

`A` and `B` are the same document-level ids as in `MListNode`. When `eventCount` is 0 the `u8` and the declarations
are **absent** and the body ends right after the header — verified on 75 empty parts across the three version groups,
which otherwise break a strict reader by one byte.

The declaration list appears only in the first part of a section; it declares `MMidiEvent` as a base class (`-2`) and
then one `-1` definition per event class, which is exactly the number the `u8` counted (7 in the first part of
that track, with `MMidiEvent` not counted). Later parts declare nothing. Do not use the `u8` as a loop bound anyway —
stop the list when no `-1`/`-2` tag follows.

An event record:

```
u8   status             MIDI status byte; note-on 0x90, CC 0xB0, program change 0xC0, aftertouch 0xD0, pitch bend 0xE0,
                        poly pressure 0xA0, SysEx 0xF0; 0x00 means a nested object follows instead
f64  position           ticks, relative to the part's content
u8   channel            0-based
u8   data1              key / controller / program number
u8   data2              velocity / value
u16  flags              bit 0x0002 = muted
u16  reserved
u16  propertyCount
propertyCount × [4-byte tag][u16 type][value]
```

Per-status tails: notes append `f64 duration in ticks`, 16 bytes (zero in every sample) and `u8 release velocity`;
SysEx appends `u32 len1, u32 len2, len2 raw bytes`; other statuses append nothing.

A status byte of `0x00` means an object sits where an event belongs: 15.x writes the score events of a part into the
same list as its notes. The object is a `-1` record that carries a body, so it is skipped the way a definition is,
except that its body length is not zero (727 bytes for a `MScoreEvent`):

```
u8     0              marker: an object follows instead of an event
tag    FF..FF (-1)
u32    nameLen, name  NUL-terminated, no BOM: "MScoreEvent" + NUL = 12 bytes
u16    version        1 for MScoreEvent
u32    bodyLen        u64 in a 64-bit file
body   bodyLen bytes, the score event's own fields
```

`eventCount` counts those objects: a 15.x part of 83 events opens with one controller event, then a score object, then
the notes. Skipping the object lands exactly on the next event, so the notes after it still decode.

Verified round trip of that first part — the parse consumes exactly the declared body (ends at 0x24326) and
yields 4 notes:

```
status 0x90  pos 0     ch 0  key 36  vel 100  5 props  duration 119  release 64
status 0x90  pos 480   ch 0  key 36  vel 100  5 props  duration 119  release 64
status 0x90  pos 960   ch 0  key 36  vel 100  5 props  duration 119  release 64
status 0x90  pos 1440  ch 0  key 36  vel 100  5 props  duration 120  release 64
```

and the DAWproject for the same clip:

```
<Note time="0"        duration="0.114423" channel="0" key="36" vel="0.787402" rel="0"/>
<Note time="0.461538" duration="0.114423" ... />   <Note time="0.923077" ... />
<Note time="1.384615" duration="0.115385" ... />
```

480 ticks × (60/130/480) s = 0.461538 s; 119 ticks = 0.114423 s; 120 ticks = 0.115385 s; 100/127 = 0.787402. The two
files agree exactly, which is the strongest evidence that the event layer is understood.

The same event layout holds in the 32-bit files and all the way back to 2.2.0. Over 227 parts taken from a 30-file
sample of every release — 2.2.0, 3.0.2, 3.1.1, 5.1.0, 5.5.0, 11.0.30, 11.0.41, 12.0.52, 14.0.5 — 215 parse to exactly
the byte their `bodyLen` announces, tails included, 17,247 events in all. The twelve that do not stop at one of the two
open cases listed in section 9 (an event with status `0x00`, and a property type `0x18` in 5.x parts). The oldest
parts are indistinguishable from the newest: 25 parts and 2,666 events exact in the 2.2.0 sample, 30 parts and 2,496
events in 3.1.1, and 23 of 25 parts in 3.0.2. Note events with 3 properties (11.x) and with 5 (14.x) both occur, and
aftertouch events (`0xD0`) have the 18-byte header with no tail at all. The demo projects of 12 through 16 agree: the
first part of each parses exactly, from 9 events in the 12.0.0 projects to 54 in the 16.0.5 one.

The whole demo set, all eight files of 12.0.0 to 16.0.5, then reads end to end: 547 parts and 23,198 events, with 27
parts stopping early, every one of them in the two autosaves of the empty template, at the score-attribute property of
section 9. The same walk over 360 project files of an 11.x sample decodes 12,743 parts and 295,556 events, 121 parts
stopping early and 14 records that carry a part's class name without being one.

### `MAudioEvent` (v6) — an audio event on the timeline

```
u16                0
f64                start in ticks
f64                length in frames
f64                source offset in samples
child              PAudioClip -> FNPath (file name) / AudioFile, or a reference to an existing clip
```

Verified: the reference-track event carries `0.0`, `17900307.78` and `114515.031`; the DAWproject's clip says
`time="0" duration="372.923079" playStart="2.38573"`. 372.923079 s × 48000 = 17900307.79 frames and
2.38573 s × 48000 = 114515.03 samples, so the project runs at 48 kHz, the length is in frames and the offset in
samples. The event's own file reference is an `FNPath` whose body is one length-prefixed file name in the NUL + BOM
form, matching the audio file the DAWproject carries.

### Mixer channel data — named records

Mixer state is not one struct per channel; it is a bag of named records inside the track's device objects, using the
attribute grammar of section 4 (`u32 nameLen`, name, `u16 type`, value):

```
"Volume"     type 2   nested group
  "Value"        type 4   f64 fader position on the tapered scale
  "AnchorValue"  type 4   f64 level in dB
"InsertFolder" type 2  nested group ("Slot", "RuntimeID", "Bypass", "SlotType", "FUID", ...)
"AudioSampleRate" type 4
"InputGain", "OutputBusValue", "Solo", "Mute", "InputPhase", ...
```

Verified: `AnchorValue` for one drum track is `-15.016412297718558`, and the DAWproject says `Volume
value="0.177492" unit="linear"`; 20·log10(0.177492) = −15.0164 dB. So `AnchorValue` is the dB figure and `Value` the
fader's internal travel. `Value` is not a linear gain, so a reader that wants a gain should use `AnchorValue`, or apply
the scale it was written with.

What that scale is, measured rather than guessed, from 1,256 `Volume` groups in the paired sample:

| `Value` | `AnchorValue` | meaning |
|---|---|---|
| 25856.0 | 0.0 | unity, the position every untouched channel sits at (all versions) |
| 0.0 | 0.0 | fully down, silence |
| −1.0 | −200.0 | "off" sentinel |
| 11134.42 | −15.0164 | the example track above |
| 27995.11 | +2.3423 | above unity |

Between the anchors the curve is close to, but not exactly, a power law: a least-squares fit gives
`dB ≈ 41.25 · log10(Value / 25856)` (i.e. gain ≈ `(Value/25856)^2.06`) with a worst case of 0.85 dB and a median of
0.13 dB over the 22 distinct interior positions found. Good enough to sanity-check an import, not good enough to
reproduce the fader exactly; treat `AnchorValue` as authoritative.

**5.x is different, and this matters for old projects:** there `AnchorValue` is `0.0` on all 372 channels checked, so
the dB value is not stored at all and the level exists only as `Value` — which must be mapped through the curve above.
11.0 and later write the dB figure whenever the channel is not at unity (164 of 170 channels were `0.0` in one 11.0
project, 1,169 of 1,256 in the 14.0.5 one).

### Plugins

Plugin identity is a plain 32-character uppercase hex string (the VST3 class id / FUID), stored as ordinary strings; the
same id also appears as text in `Plugin UID`-style records and next to the plugin's state. Verified by searching for the
id the DAWproject exports for a project instrument: five occurrences, all in the instrument's track objects. Plugin
state is an opaque byte blob (`audioComponent`, `editController`, `VstW`/`CcnK` for VST2) with no length-prefixed
structure inside; the DAWproject export strips it into `plugins/<uuid>.vstpreset` files, which is why the export is
68 MB for a 4.8 MB project.

## 6. Where the arrangement lives

`PArrangement` (body 0x156 .. 0x47C54A, 4,703,220 bytes) holds `MRoot`, which holds `MTrackList`, which holds one record
per top-level track in track order. The order matches the DAWproject's `<Structure>` exactly (verified: 33 children for
33 exported tracks, from the `Input/Output` folder through `Rack Instruments`). Track classes:

| class | meaning |
|-------|---------|
| `MFolderTrack` | folder track; contains a nested `MTrackList` and its own `MTrack` |
| `MInstrumentTrackEvent` / `MMidiTrackEvent` / `MAudioTrackEvent` | one track: its `MListNode` (events) plus its mixer/device object (`MInstrumentTrack`, `MMidiTrack`, `MAudioTrack`) |
| `MTempoTrackEvent` / `MSignatureTrackEvent` / `MMarkerTrackEvent` | conductor tracks, children of the master `MListNode` |
| `MAutomationTrackEvent` → `MAutoListNode` → `MParamEvent` | automation lanes; most `MParamEvent` records are 18 bytes (f64 position, f32 normalised value, 6 bytes curve/flags), curves are longer |
| `MHitPointEvent` | audio analysis hit points (2,507 in this project) |
| `MTrackVariationCollection` / `MTrackVariation` | track versions |

Sibling objects of `MTrackList` inside `MRoot` are `FAttributes` (arrangement settings), `CmString`, `CmArray`,
`PDrumMapPool`/`PDrumMap` (drum maps), `PMarkerAttributeSettings`, `PSnaMidiSetup`, `VisibilitySyncGroupSettings`,
`ConfigurationsManager`, `PInstrumentPool`, `PControllerAutomationSetup` — i.e. project-wide state that is not
musical content.

`MParamEvent`-based automation stores `timebase == 1` plus `f64 1.0` when positions are linear seconds instead of ticks;
a reader must check that flag before interpreting positions.

## 7. `.cpr` and DAWproject side by side

The paired project is the best illustration of what converting costs.

| | `.cpr` (closed, binary) | `.dawproject` (open, XML) |
|---|---|---|
| Container | chunked binary, 4.8 MB | zip: `project.xml` (1.6 MB) + 52 `.vstpreset` + one WAV |
| Time base | ticks (480 PPQ) and samples, per field | normalised to seconds in `<Lanes timeUnit="seconds">` |
| Tempo | 22-byte points, first = 130 BPM | `<Tempo value="130">` |
| Time signature | 16-byte points | `<TimeSignature numerator="4" denominator="4">` |
| Tracks | `MTrackList` → 33 records in order | `<Structure>` 33 `<Track>` in the same order |
| Note | 113-byte binary record with properties | `<Note time duration key vel rel>`, properties dropped |
| Fader | `Volume.Value` (travel) + `Volume.AnchorValue` (dB) | `<Volume value="0.177492" unit="linear" min="0" max="2">` |
| Plugin | FUID string + opaque state blob | `<Vst3Plugin deviceID=deviceName>` + `plugins/<uuid>.vstpreset` |
| Audio | `MAudioEvent` + `FNPath` + `AudioFile` (frames, bit depth, rate) | `<Audio ... path>` + the WAV in `audio/` |
| Not carried over | per-event properties (`GLFX`, `Pler`, `TDRH`, ...), object ids, hit points, window/editor layouts, drum maps, automatable-parameter paths | — |

So the export is lossy in exactly the places where the binary format is "more than musical data": editor layouts, hit
points, per-event MIDI properties, internal object identity. It is faithful for everything a DAW needs to reproduce
audio: tempo, signatures, track structure, notes, levels, plugins, file references.

## 8. How to read one

Reference implementation used for every number in this document (the paired sample, 4.8 MB, parses in a couple of
seconds in CPython):

```python
def read_container(data):
    assert data[:4] == b"RIF2"
    size = int.from_bytes(data[4:12], "big")
    assert data[12:16] == b"NUND" and 0x10 + size == len(data)
    chunks, o = [], 0x10
    while o + 12 <= 0x10 + size:
        name = data[o:o + 4].decode("latin-1")
        n = int.from_bytes(data[o + 4:o + 12], "big")
        chunks.append((name, o + 12, n))
        o += 12 + n
    return chunks

def walk_arch(data, A, size):
    """Yield (class, version, body_start, body_end) for every record; tolerates unknown bytes."""
    classes, nodes, j, E = {}, [], A, A + size
    while j + 16 <= E:
        v = int.from_bytes(data[j:j + 8], "big")
        if v in (0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFE):
            nl = int.from_bytes(data[j + 8:j + 12], "big")
            ns = j + 12
            if 1 <= nl <= 96 and data[ns + nl - 1] == 0:
                name = data[ns:ns + nl - 1].decode("ascii", "replace")
                ver = int.from_bytes(data[ns + nl:ns + nl + 2], "big")
                if name and all(c.isalnum() or c in "_:" for c in name):
                    classes[j - A] = name
                    if v == 0xFFFFFFFFFFFFFFFF:
                        bs = int.from_bytes(data[ns + nl + 2:ns + nl + 10], "big")
                        body = ns + nl + 10
                        if body + bs <= E:
                            nodes.append((name, ver, body, body + bs))
                            j = body
                            continue
                    j = ns + nl + 2
                    continue
        elif (v & 0x8000000000000000) and (v & 0x7FFFFFFFFFFFFFFF) in classes:
            bs = int.from_bytes(data[j + 8:j + 16], "big")
            body = j + 16
            if body + bs <= E:
                nodes.append((classes[v & 0x7FFFFFFFFFFFFFFF], 0, body, body + bs))
                j = body
                continue
        j += 1
    return nodes
```

For a `RIFF` file the same code needs three widths changed: tags are 4 bytes (`0xFFFFFFFF` / `0xFFFFFFFE`), body
lengths are 4 bytes, and the reference mask is `0x80000000` / `0x7FFFFFFF`. Everything else is identical.

Then, per class, decode bodies with the layouts in section 5. Working rules that saved the most time:

1. **Trust `bodyLen`.** It bounds every object, so unknown classes can be skipped; a candidate record that does not fit
   its parent is a false positive from the byte scan.
2. **Never assume alignment.** Records begin at arbitrary offsets; strings are not padded. Scanning must be byte-wise.
3. **Prefer the most specific match first** when scanning: a valid `-1`/`-2` header (printable class name, sane version
   ≤ 64, body inside the parent) beats a `0x80…` reference, which beats a plain number.
4. **Strings include their NUL** in the length, and may carry `EF BB BF` after it — or inside the length, in 15.x.
   Strip a trailing BOM and a trailing NUL in either order, and skip a BOM that follows the length as well.
5. **Read tempo and signatures with the table layouts**, not with the attribute grammar; they are fixed structs.
6. **Positions are ticks** (480 PPQ) unless a companion flag says linear seconds/samples; audio offsets are samples at
   the project rate (`AudioSampleRate`).
7. **Cross-check with an export** whenever a new class is decoded: DAWproject states the same musical facts in
   seconds, which makes wrong offsets obvious immediately.
8. **Branch on the container, not on the version.** Tag, body-length and reference widths follow the magic; the
   application version in `PAppVersion` says nothing about which container the file uses.
9. **Expect the one-byte special case.** A MIDI part with no events has no class-declaration byte, so a reader that
   always consumes it drifts by one byte and then misreads the rest of that section.
10. **Treat a chunk size of 0 as "to the end of the file"**, and treat a section whose records do not add up as damaged
   rather than as a variant: 23 of 3,020 files are broken that way and nothing else in the corpus is.
11. **Read `PAppVersion` before trusting anything else.** Four fields means the pre-5 generation (section list order,
    `Devices` as an opaque `FMemoryStream`); eight fields means the layouts in section 5 apply as written.

## 9. What is not decoded yet

Honest list, so nobody re-derives these:

- The track's own name, in 11.0 and 12.0 files whose track records carry neither an `MListNode` nor a nested
  `MTrackList` (section 6): the name sits in the body but not at a fixed place this reader found, so those tracks come
  out unnamed. Folders and the tracks of 12.x on do name theirs.
- Which track the parts that an 11.0 file keeps at the level of its track list belong to. They are records of the list
  itself, `…/MTrackList/MMidiPartEvent`, in runs between two tracks, and they decode like any other part: 2,547 of the
  12,743 parts of the 11.x corpus sit there, in 162 of its 360 files (11 projects). One run holds parts of several
  tracks — a kick, two hi-hats, a lead — at positions from bar to bar, so it is a pool, not one track's list. Names and
  positions say what the parts are but not whose they are, and the importer leaves them out, saying how many.
- Which class a track record is holds the parts. `MDeviceTrackEvent`, `MDrumTrackEvent` and `MInstrumentTrackEvent` are
  all mapped to an instrument track, since the engine has one kind of track for all three; a track class this reader has
  never seen is counted, not guessed at (section 6).
- What the two document-level ids `A` and `B` of a part's event list mean. They are not offsets and are identical for
  every part of a document; guesses (document ids, class ids) are unverified.
- The `u16` at the start of `MMidiPartEvent` and `MAudioEvent` bodies (always 0 in the samples), and the `f64 1.0` and
  `u32 0` of a track list's header.
- The `0x0006` marker that opens every attribute group of type 2. It never changes, so it is untested as a field.
- The classes 15 and 16 bring, beyond their names: score symbols (`MScoreEvent`, `GlobalScoreSymbolsTrack`,
  `ScGlobalPart`, `ScMeasureTrack`, `ScAttrib`), play ranges (`MPlayRangeEvent`, `MPlayRangeListItem`,
  `MPlayRangeTrackEvent`, `MPlayOrderList`), `PatternEditorProjectData`, `ProjectLyricsSettings`, `SoloManager`,
  `SpectralTimeStretching::Preset`. They are droppable by `bodyLen` until somebody imports scores, play ranges or
  patterns, and the same is true of the `Previewdata` section of 15.0.0.
- `MTrackVariationCollection` / `MTrackVariation` bodies (track versions, 11.0+), `PChordTrackParam`,
  `ScaleNoteAssistantObject`, `PMarkerAttributeSettings`, `PDrumMap` internals, and `MTimeScaleTrack` (132 files of
  the 1,194 5.x files, the only class that is confined to one release family).
- `MAutomationTrack` curve data beyond `MParamEvent` (bezier control points in `MParamEventCurveRationalBezier`).
- Score events, in the parts that hold them. Their *framing* is decoded (the `0x00` marker of the event list above),
  their body is not: nothing imports score symbols yet, so a part that holds them keeps only its MIDI events.
- The event property type `0x22` (34). In the 15.x score parts it carries an 18-byte value whose first four bytes look
  like an object reference (`80 36 FF 7B`, an instance tag naming a record above it), and a part stops decoding at the
  first one: 27 of the 547 demo parts do. Ten 5.x parts stop at a property of type `0x18` (24) the same way — either a
  type only those releases write, or a wrong length in the event before it; the bytes after it are not self-describing
  enough to tell. Everything behind such a property stays unread.
- The interior of the pre-5 `Devices` section. It is an `FMemoryStream` blob with its own framing: readable fragments
  (`Mixer`, `Device Root`, `VST Mixer`, `Channels`, device names), no attribute grammar, and none of the field names
  section 5 relies on — `AnchorValue` appears in 0 of the 833 pre-5 files. Mixer state of a 2004–2005 project has to
  be decoded separately, if at all.
- 23 files in the corpus are unfinished saves and parse as neither: their `PAppVersion` reads fine (5.1.0, the same
  release as 977 files that do parse), but the chunk holding the arrangement has size 0, the record chain desynchron-
  ises after nine records, and the file ends inside a name. Treat them as damaged rather than as a fourth dialect;
  they are the only files of the 3,020 that fail (10 more are empty).
- Why a file is written as `RIFF` or `RIF2`. Same application version writes both, no field in the file records the
  choice, and file size does not explain it (a 27 MB project is 32-bit, a 651 KB one is 64-bit).
- Whether the `u8` in `MMidiPart` always counts exactly the `-1` definitions. Verified in an 11.0 and a 14.0.5 file
  (7 counted, 8 declared, the base class making the difference); 5.x was not checked in detail.
- What the empty `PAppVersion` field between platform and encoding is for; it is empty in all 2,177 files that have
  it.

## 10. What this means for GNUbase

GNUbase projects are DAWproject files ([architecture.md](architecture.md), rule 7), and that stays. This format matters
only as an **import** source, because the installed base of projects is in it. Two properties drive the design:

- Reading is cheap and safe. A size-driven walk with the class registry needs no guessing beyond record boundaries, and
  unknown classes (plugin blobs, editor state) can be dropped without touching them. Everything musical —
  tempo, signatures, tracks, parts, notes, levels, plugins, audio references — is decoded and cross-checked here.
- Writing is unattractive. Object identity is a byte offset, so any edit rewrites the file behind it; there is no
  reason to reproduce that when DAWproject is the storage format. Import should be one-way, then save as DAWproject.

One caveat for old imports: a 2.x/3.x project keeps its mixer inside the opaque `Devices` stream (section 9), so the
level of a channel cannot be recovered with the layouts here. Tracks, parts, notes, tempo, signatures and audio
references come out of those files unchanged, and levels will have to be taken from the stream's own format or
imported at unity.

For an importer, the mapping is the one in section 7: `MTrackList` order becomes track order, ticks become the internal
time base, notes and events become the engine's event lists, `AnchorValue` becomes the channel level, FUIDs are matched
against installed plugins (unknown ones import as missing-plugin placeholders), and `FNPath` gives the audio file to
copy or reference. Everything in section 9 is either droppable or must stay untouched until it is understood.

### What `cprFile.import` does today

The command reads a project file, maps its arrangement (`engine/document/cprconvert.h`) and adds what it finds through
the same edit commands a client would send, so the whole import is one undo step:

| in the file | in the project |
|-------------|----------------|
| a track list, folder tracks | tracks in the same order, folders with the tracks they hold |
| `MInstrumentTrackEvent`, `MDeviceTrackEvent`, `MMidiTrackEvent`, `MAudioTrackEvent` | instrument, MIDI and audio tracks |
| `MMidiPartEvent` with its `MMidiPart` | a MIDI part on the track that encloses it |
| a note (`0x90` with a length) | a note: 480 ticks of the file are `g_ticksPerQuarter` here |
| control change, poly and channel pressure, program change, pitch bend, SysEx | controller events |
| `MTempoTrackEvent`, `MSignatureTrackEvent` | the project's tempo and time signatures |
| the conductor's other tracks | nothing: they get no track, and the command says so in its warnings |

What it leaves out is in the command's warnings, and in section 9: audio events (their clips are not decoded), the
mixer, plugins, automation, markers, chords and the audio files themselves.
