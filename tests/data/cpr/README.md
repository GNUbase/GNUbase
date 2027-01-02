# Project files for the reader's tests

Real project files of the reference application, small and with everything personal taken out. `tests/cpr_tests.cpp`
and the importer's tests read them; `tests/testutils/cprfile.h` builds the ones that do not have to be real. The format
is described in [docs/cpr-format.md](../../docs/cpr-format.md).

| file | generation | container | bytes | covers |
|---|---|---|---|---|
| `cpr-2.2-midi.cpr` | 2.2.0 | `RIFF`, 32-bit | 27,485 | four sections with the arrangement first, `FMemoryStream` devices, the 52-byte version block, no BOM, one MIDI part with 32 events |
| `cpr-3.1-midi.cpr` | 3.1.1 | `RIFF`, 32-bit | 31,256 | five sections, `ProjectLayouts`, one MIDI part |
| `cpr-5.1.cpr` | 5.1.0 | `RIFF`, 32-bit | 43,016 | six sections with the version first, `FAttributes` devices, `Metadata`, the 81-byte version block, BOM in names |
| `cpr-11-arrangement.cpr` | 11.0.41 | `RIFF`, 32-bit | 188,357 | seven sections with `ComputerGuid`, a real arrangement with tracks, mixer values and automation |
| `cpr-14-64.cpr` | 14.0.5 | `RIF2`, 64-bit | 161,133 | the 64-bit container: 8-byte object tags, 24-byte part headers |

Byte counts and SHA-256, so that a reviewer can tell a fixture apart from one swapped out later:

```
cpr-11-arrangement.cpr  188357  6fa458444fb2c90c04de5474e6583ac918eb4a719b8bb16a71d81b95d923c8e5
cpr-14-64.cpr           161133  0c5a77e365904f274b9ecdf4d53a991a0838a6b3e012dbec617f5c37f7fb652c
cpr-2.2-midi.cpr         27485  af776d4764bcb06df8aa84eb90d40714fa84d5e59c1c423bc88f961b8acbc384
cpr-3.1-midi.cpr         31256  21fbffcdf4e336d2f2793f2c0e9da3b690989883cc1d44d800fdb89090ee96af
cpr-5.1.cpr              43016  b0d463f7800706ead6a61dbad132dc7301d2d960a2c0d56b4ad0fd3d0b5d579d
```

## How they were made

`tools/cpr-fixtures.py <source> <target>`, one file at a time, from private projects that never enter the repository.
The tool overwrites text and nothing else, because an object in such a file is identified by its byte offset: changing a
single length would invalidate every reference behind it. Each string keeps its length, so the files stay valid
projects.

- **Replaced with filler** of exactly the same length: track, part, marker and file names, paths, device and plug-in
  names, the machine id in `ComputerGuid`, and the application name in the version block.
- **Kept:** chunk names, section names, class names, the version block's version, build date, platform, encoding and
  locale (they say which generation of the format a file is in), a short list of field names the tests read, and every
  number — positions, ticks, values, sizes.

Every fixture was checked afterwards the way the reader reads it: the chunk walk ends on the file's last byte, every
section's record chain adds up, and a MIDI part parses to the byte its length announces. The two MIDI fixtures keep the
notes of the original: `cpr-2.2-midi.cpr` has one part with 32 events.

The class names of this format are its structure, so they stay, but for one thing: a product name inside one is
overwritten with filler of the same length as well. The reader doesn't read those classes. The tool takes the names from
the private list of the git hooks, and the files were searched for every name on it, in any case and as UTF-16.

## Why not only these

Fixtures like these cost review attention, are hard to extend and cannot show a deliberately broken file. Most tests
therefore build their files in code (`tests/testutils/cprfile.h`), and these five are the check that what we build
matches what the reference actually writes.
