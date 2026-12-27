# Importing other applications' project formats

Result of the spike #203. Status: proposed; a maintainer decides which importers get a ticket. It surveys which project
formats are worth importing beyond DAWproject, and whether that is technically and legally feasible. The survey is from
December 2026 and from public sources, listed at the end.

## Summary

1. **DAWproject stays the main way in.** Several applications write it, so their users need nothing else.
2. **Converters already cover much of the rest.** Two free ones turn other project files into DAWproject files, which
   GNUbase opens today. Saying so in the user documentation costs almost nothing and comes first.
3. **REAPER projects are the first importer to build**: a text format, plugin states included, with a free converter to
   compare with.
4. **Ableton Live sets are the second**: gzipped XML, no specification, a large group of users.
5. **FL Studio, Logic Pro and Pro Tools files are not worth an importer of our own.** Their formats are closed, change
   between versions and in one case are obfuscated. The exchange formats those applications export are the way: AAF
   (#201), OMF (#202), MIDI files.
6. **Every importer is a converter to GNUbase's own project model**, run on a job thread, that reports what it leaves
   out.

## What GNUbase reads already

DAWproject files as its own format ([project-files.md](features/project-files.md)); tracks from other projects and track
archives ([track-presets.md](features/track-presets.md)); MIDI files ([midi-files.md](features/midi-files.md)); OMF 2.0
audio tracks ([omf.md](features/omf.md)), AAF audio tracks ([aaf.md](features/aaf.md), #201). MusicXML is proposed in
[notation-editor.md](notation-editor.md). The reference itself imports only exchange formats and its own vendor's
projects (reference manual pp. 200, 1543-1553), so everything below goes beyond it and none of it is needed for the
first release.

## Formats

| Format | File | Open to read? | Free code to learn from | Verdict |
|---|---|---|---|---|
| Applications with DAWproject export (Bitwig Studio, Studio One, n-Track Studio and others) | `.dawproject` | open format, MIT-licensed | the format's own library | **done**; test with files each of them writes |
| REAPER | `.rpp` | plain text, nested blocks; no full specification, but readable and stable over many versions | ProjectConverter (LGPL-3.0), converts both ways with DAWproject | **first importer** |
| Ableton Live | `.als` | gzipped XML, undocumented; the structure changes between major versions | DawVert (GPL-3.0, Python), several smaller parsers | **second importer**, for a stated range of versions |
| Ardour | `.ardour` | XML, documented by its GPL source | Ardour itself | good candidate for a contributor: easy and clean, few users |
| LMMS | `.mmp`, `.mmpz` | XML, plain or compressed | LMMS itself (GPL), DawVert | the same; its projects lean on its own instruments, so little beyond notes would play |
| FL Studio | `.flp` | binary event stream, undocumented, new events with most versions | PyFLP (GPL-3.0; the original stopped before version 24, a fork reads up to 26), DawVert | **no**: DawVert converts it, and a reader of our own would need work for every new version |
| Logic Pro | `.logicx` | a bundle with an undocumented binary | small research projects, each for single versions | **no**: Logic exports AAF, Final Cut Pro XML and MIDI files |
| Pro Tools | `.ptx`, `.ptf` | undocumented binary, obfuscated | ptformat (LGPL-2.1-or-later): versions 5 to 12, audio and MIDI regions only | **no**: AAF carries more; see "Legal" |
| Tracker modules | `.mod`, `.xm`, `.it`, `.s3m` | documented by many players | DawVert and others | **no**: a pattern with effect commands doesn't map onto tracks and plugins |
| The reference's own projects | closed binary | no specification; recent versions export DAWproject | none known to be public | **for the maintainer**, see below |

### What an import can bring over

| | REAPER | Ableton Live |
|---|---|---|
| Tracks, folders, colors, names | yes | yes; groups become folder tracks |
| Tempo and time signature | yes, with linear tempo ramps | yes, automated on the master track |
| Audio events, fades, gain, media by path | yes; takes become lanes | yes; warp markers map onto GNUbase's warp markers, but the stretching sounds different |
| MIDI notes and controllers | yes, stored as MIDI events with tick offsets | yes, notes as XML; expression curves of notes |
| Volume, pan, mute, sends | yes | yes; send levels need its own scale |
| Automation | volume, pan, mute and plugin parameters | the same, by id references |
| VST3 and CLAP plugins with state | yes, the state is embedded as Base64 | VST3 yes |
| Built-in effects and instruments | no, a disabled placeholder with the name | no, a disabled placeholder with the name |
| No counterpart in GNUbase | item effects, routing matrices beyond sends | session view clips: imported into the pool, not onto the timeline |

The entries come from the documentation of the converters and parsers above. The first step of an importer's ticket is
to check them against files saved by the application itself.

## Design

- **Converter, not a second loader.** An importer reads the foreign file into its own small structures and builds a
  `document::Project`, which then takes the path `project.load` and `track.import` take: checks, repairs, warnings,
  media search, missing plugins. Nothing behind the importer knows which application the file came from.
- **One command**, `project.import` with a path and an optional format, found by content rather than by extension. It
  makes a new project without a file, as Save As must not overwrite the original. File > Import lists the formats.
- **A report.** The result lists what was left out or approximated, by track. It is shown like the warnings when a file
  is loaded.
- **Hostile input.** Project files come from strangers. Unzipped sizes, nesting, counts and text lengths have limits;
  XML entities aren't expanded; a media path is only read as audio, never executed or written to; embedded plugin states
  go to plugins only in their host processes. Each reader gets a test with cut and altered files, which CI runs under
  the sanitizers.
- **Code.** `src/engine/import/<format>`, with pugixml and miniz for XML and compression, both in the repository
  already. No new dependency is needed for either importer.
- **Tests.** Small files saved by the application itself, made by us and stored in Git LFS, and a comparison with what
  the free converter makes of the same file.

An importer as a Lua script was considered, since scripts can create everything through the engine API. It fits one-off
conversions by users, but reading hostile binary or compressed input, speed with large projects and a single undo step
speak for C++.

## Legal

This is a summary for planning, not legal advice.

- **Reading a format is generally allowed.** In the EU the Court of Justice held in *SAS Institute v World Programming*
  (C-406/10) that the format of a program's data files isn't protected as a part of the program by the directive on
  computer programs, and that a lawful user may observe and test a program to learn the ideas behind it, whatever its
  license says. Article 6 of Directive 2009/24/EC permits decompiling for interoperability under narrow conditions. We
  don't need it and shouldn't use it: work from files we saved ourselves.
- **Rules for a reader.** Use files that we made or that came with permission; no decompiled or leaked code and no
  confidential documents; write down where each finding comes from; name the other product only to say what the import
  reads.
- **Free code.** LGPL-2.1-or-later, LGPL-3.0 and GPL-3.0 code may go into GNUbase with its notices, so the converters
  above can be used as well as read.
- **Obfuscated files are a different matter.** Undoing an obfuscation can count as circumventing a protection measure in
  some countries, with exceptions for interoperability that differ between them. That is one more reason to leave Pro
  Tools sessions to AAF.
- **Test files and media.** Demo projects that come with a product aren't ours to publish. They stay out of the
  repository.

## The reference's own projects

Users who switch bring these. Recent versions export DAWproject, which GNUbase opens, so someone who still has the
application can take each project over. What is left are old projects without the application. A reader for them would
have to be worked out from saved files, as there is no specification. The naming rules of [CLAUDE.md](../CLAUDE.md) also
need an answer for what the menu entry, the code and the file extension in them may be called. Whether to go there is
the maintainer's decision, so this page makes no proposal.

## Proposed tickets

1. Documentation: opening projects of other applications through DAWproject and the free converters, with test files
   from the applications that write DAWproject.
2. `project.import` with the report, and REAPER projects as its first format.
3. Ableton Live sets, for the current and the previous major version.
4. For contributors: Ardour and LMMS.

## Sources

- DAWproject and the applications and converters it lists: <https://github.com/bitwig/dawproject>
- ProjectConverter: <https://github.com/git-moss/ProjectConverter>
- DawVert: <https://github.com/SatyrDiamond/DawVert>
- PyFLP and its fork: <https://pypi.org/project/pyflp>, <https://github.com/Meowrium/PyFLP>
- ptformat: <https://github.com/zamaudio/ptformat>
- Live sets: <https://github.com/offlinemark/dawtool>
- Logic Pro: <https://support.apple.com/guide/logicpro/lgcpc38ca549/mac>,
  <https://github.com/jonkubis/LogicProFormatWriter>
- Directive 2009/24/EC: <https://eur-lex.europa.eu/eli/dir/2009/24/oj>; case C-406/10:
  <https://eur-lex.europa.eu/legal-content/EN/TXT/?uri=CELEX:62010CJ0406>
