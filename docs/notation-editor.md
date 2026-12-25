# Notation editor: requirements and scope

Result of the spike #204. Status: proposed; a maintainer decides on the scope below before the tickets are opened. It
covers what the reference's separate score editor manual (version 15, 174 pages, cited here as "score manual, p. N")
describes, MusicXML import and export, what GNUbase has already, and what to build in which order.

## Summary

- **Build it as a MIDI editor that shows notation**, as the reference does (score manual, p. 6), not as an engraving
  program. It opens the same parts as the key editor, changes them with the same engine commands, and works out rhythm,
  spelling, voices and clefs by itself.
- **Transcription is the core and goes into the engine**, headless: from a part's notes to bars, voices, rests, ties,
  tuplets and beams. The editor, MusicXML export and MCP all read its result.
- **MusicXML comes early**, since it lets users finish a score in a notation program before GNUbase's own page layout
  exists. The project files of the notation program that the reference exchanges files with (score manual, pp. 166-167)
  are out of scope.
- **Page layout, printing and PDF come last**, and the detailed engraving settings only where users ask for them.
- **No notation library.** GNUbase draws the notation itself, with a music font under the SIL Open Font License.

## What the reference has

| Area | Contents | Score manual |
|---|---|---|
| Notes and score | MIDI notes stay as played; the score adds voice, spelling, grouping and beams | p. 6 |
| Instrument types | chosen from the track's name and note range; decide staves, clef, transposition, voices | pp. 6-7, 73-80 |
| Display quantize | what rhythm the notes show, automatic or fixed, for tuplets and others apart, swing; per track, and from a position on by events | pp. 8, 77, 157-160 |
| Interpretation | notes filtered by pitch (key switches); staccato, slurs, pedal lines and grace notes found in the playing; gaps filled | pp. 78, 91-92 |
| Views | pages as printed, or one continuous page; concert or transposed pitch | pp. 9, 11, 141 |
| Window | toolbar, note input toolbar, info line, visibility tab with layouts and tracks, symbols tab | pp. 14-43 |
| Input | with the mouse, step input, recording; a caret with a rhythmic grid; text entry fields for items | pp. 12, 95-101 |
| Editing | select, copy, lengths, pitches, voices, staves, moving in rhythm, exploding to voices or tracks | pp. 102-111 |
| Items | clefs, key and time signatures, tempo, dynamics, ornaments, repeats, tremolos, barlines, pauses, playing techniques, text, lyrics, chord symbols, markers, pedal lines | pp. 27-43, 112-135 |
| Drums | staff, grid or single lines; noteheads and voices from the drum map | pp. 75, 136-140 |
| Fretted instruments | tablature, tunings, capo | pp. 75-77, 142 |
| Note looks | noteheads, beams, beat groups, spelling, hidden notes, grace notes | pp. 145-157 |
| Layouts | a synchronized one and custom ones, each with its tracks and settings | pp. 8, 44-48 |
| Engraving and notation settings | fonts, spacing, staff labels, bar numbers, rests, accidentals, beam and note grouping | pp. 48-91 |
| Pages | size, margins, bars per system, systems per page, printing, PDF | pp. 58-61, 161-164, 169 |
| Exchange | MusicXML both ways, PDF, project files of one notation program | pp. 165-169 |

## What GNUbase has

- **Notes** with articulations, a lyric syllable and mute ([lyrics.md](features/lyrics.md),
  [articulation-maps.md](features/articulation-maps.md)). They stay the only copy of the music. A note's `voice`, soprano
  to bass, is not a notation voice: it is the voice of a chord's voicing that Assign Voices to Notes gives the note
  ([chord-track.md](features/chord-track.md)). The transcription works out notation voices on its own and doesn't read
  it.
- **The project's** time signatures, tempo, markers, chord track and root keys, which the score shows and doesn't store
  again.
- **Drum maps' score settings**: instrument type, display note, notehead, voice, technique
  ([drum-editor.md](features/drum-editor.md)).
- **A small notation drawing** in the event display's Scores part data mode
  ([event-display.md](features/event-display.md)): clef by range, noteheads, flags, beams, accidentals. It draws notes
  with the lengths they have and has no rests, ties, tuplets, voices of pitched instruments or spacing, so it shows an
  overview and is not a base for the editor. Once the transcription exists, this mode can use it.
- **The shared MIDI editor frame**: selection, tools, step input, quantize panel, transpose, info line, lower zone and
  own window ([midi-editors.md](features/midi-editors.md)).

What is missing: key signatures (a root key has no mode and doesn't change along the project), staves, clefs, notation
voices, display quantize, notation items, layouts, a music font.

## Design

```mermaid
flowchart LR
  Notes["Notes, signatures,<br>chords, lyrics"] --> T["Transcription<br>(engine)"]
  Settings["Track score settings,<br>score events"] --> T
  T --> Score["Score: bars, staves, voices,<br>chords, rests, ties, tuplets"]
  Score --> Q["score.get: MCP, Lua"]
  Score --> X["MusicXML export"]
  Score --> L["Layout: spacing, stems,<br>beams, collisions (UI)"]
  L --> E["Score editor"]
  X2["MusicXML import"] --> Notes
  X2 --> Settings
```

- **Transcription** (`src/engine/score`): a function of the notes and settings, with no UI and no audio thread involved.
  It goes bar by bar, so that an edit works out only the bars it touches. The steps are: filter pitches; split into
  staves and voices; choose the rhythm per beat between straight and tuplet grids by the least change; fill gaps; write
  lengths as notes with ties at the beats the signature stresses; spell pitches by the key signature and the line's
  direction; group beams. The same input gives the same score, so golden text files test it.
- **What the project stores**, beyond the notes: per track the instrument type, staves, clef, transposition, display
  quantize and interpretation; per project the key signatures; and score events at a position on a track (clef, display
  quantize, dynamics, text and so on). Per note only what the user overrides: spelling, staff, notation voice (a field of
  its own, apart from the note's `voice`), hidden, notehead, grace note. They go into GNUbase's own entry of the
  DAWproject file, as DAWproject has nothing for them.
- **Commands** are `score.*`, with the note commands as they are: a pitch dragged in the score is a `note.set`.
  `score.get` returns the transcription of a range, which MCP, Lua and tests use.
- **Layout and drawing** are the UI's. One canvas element draws a system from glyphs of the music font and lines, like
  the other canvas elements ([canvas.md](features/canvas.md)); its colors come from the style sheets.
- **Playback of dynamics and techniques** goes through articulation maps and controllers. The score editor adds no
  second way to change how notes sound.

### Why no library

| Candidate | License | Verdict |
|---|---|---|
| Verovio | LGPL-3.0 | An engraver from encoded scores to SVG, in C++20, with a MusicXML importer. It gives finished pages, and GNUbase's code is C++17. An editor needs the way back from every glyph to its note and an update for each dragged note, which here means encoding the bar, engraving it and reading the SVG. It doesn't do the transcription. A candidate for the pages of slice 7, if our own layout isn't good enough for print. |
| MuseScore's engraving code | GPL-3.0 | The best result, but it is part of an application on another UI framework and has its own document model. |
| Own layout with a SMuFL font | none; the font SIL OFL 1.1 | **Proposed.** Continuous view needs spacing, stems, beams and collisions of one system, which is manageable. Fonts such as Leland and Bravura share the SMuFL layout, so the font can change, and ship with their license files like the others in `resources/fonts`. |

## MusicXML

MusicXML 4.0 is a final report of the W3C's Music Notation Community Group, under its Final Specification Agreement, and
its schema is free to use. Files are plain XML (`.musicxml`, `.xml`) or zipped (`.mxl`); GNUbase has both readers it
needs, pugixml and miniz.

**Export** (score manual, p. 168) writes `score-partwise` from the transcription: for each track a part with its name,
staves, clefs, key, time, transposition, notes with voice, type, dots, ties, tuplets, beams, accidentals, grace notes,
articulations, lyrics, chord symbols, tempo, dynamics and text. The reference exports a layout; before layouts exist,
GNUbase exports the tracks the command names, or every MIDI and instrument track. The reference writes `.xml`; GNUbase
also offers `.musicxml` and `.mxl`.

**Import** (score manual, pp. 165-168) makes a new project, or adds tracks to the open one as the MIDI file import does,
with a track for each part: notes with pitch, duration, voice, staff, spelling and velocity, ties joined into one note,
tempo, time and key signatures, chord symbols, lyrics, and the score events that exist by then. What has no counterpart
is listed in the result instead of being dropped silently. Not in the first version, as in the reference's own list of
limits: nested tuplets, beams across staves, engraving options and fonts.

A MusicXML file is input from anywhere: the importer limits sizes, unzipped too, and reads no external entities.

Tests: export and import back give the same notes and score; the exported files validate against the schema in CI; and
files written by other programs import, with a license that lets them be kept in the repository.

## Scope and slices

Each slice is useful by itself and is a ticket, or a few, with tests first.

| Slice | Contents | Needs |
|---|---|---|
| 1. Transcription | `src/engine/score`: rhythm, rests, ties, tuplets, voices, staves, spelling, beams; key signatures in the project; `score.get` | none |
| 2. MusicXML export | `musicXml.export`, File > Export > MusicXML | 1 |
| 3. Read-only editor | the score editor in the lower zone and its own window, continuous view, tracks on staves, music font, cursor, selection shared with the other editors | 1 |
| 4. Note editing | draw, erase, split, glue, trim, lengths, pitches, voices, step input, info line, instrument type and display quantize settings | 3 |
| 5. MusicXML import | `musicXml.import`, File > Import > MusicXML | 1; items as far as they exist |
| 6. Items | clefs, dynamics, text, lyrics, chord symbols, playing techniques from articulation maps, pedal lines, repeats; the symbols tab; then drums and grace notes | 4 |
| 7. Layouts and pages | layouts, page view, transposed parts, project information, printing and PDF | 6 |
| 8. Later, on demand | tablature, slashes, notehead sets, engraving and font style dialogs, exploding | 7 |

Slices 1 and 2 are worth building before any UI: they give users a way into notation programs. Slice 1 is the riskiest,
so it comes first and is tested with played, not only quantized, recordings.

**Out of scope:** project files of notation programs, a second place to store notes, handwritten or scanned input.

## For the maintainer to decide

1. Whether the scope and the order above are right, and then the milestone for slices 1 to 5.
2. Whether key signatures become events of a track of their own or part of the signature track. The reference enters
   them in the score (score manual, p. 113). Proposed: project-wide events shown in the signature track, and per-track
   exceptions only on import.
