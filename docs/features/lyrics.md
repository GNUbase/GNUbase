# Lyrics on notes

Lyrics (#1860) are a syllable on a note, for vocal writing and for a vocal synthesis instrument. The reference manual
has no such feature, so the behaviour is GNUbase's own. Not to be confused with a MIDI file's lyrics events in the list
editor ([list-editor.md](list-editor.md)): those are events of their own at a time, a note's syllable is part of the
note.

## In the engine

A note's `lyric` is `{text, hyphen, extender, language, phonemes}`, each left out while it has its default, and a note
without one has no `lyric`:

- `text`: the syllable.
- `hyphen`: it joins the syllable to the next one of the same word.
- `extender`: the syllable of an earlier note is held over this note (the text is empty then).
- `language`: such as `en`, empty for the project's.
- `phonemes`: the pronunciation, as the vocal instrument takes it, empty to let it look the text up.

A syllable is typed as in a lyrics lane and a MIDI file: a trailing `-` is the hyphen (`hel-`), `_` alone the extender.
Texts and pronunciations are at most 256 bytes.

Commands, each one undo step, announced with `note.changed`, and nothing at all if they change nothing:

- `lyrics.set` types the syllables of notes, each item `{note, text, language, phonemes}`; what an item leaves out
  stays, empty `text` takes the syllable away.
- `lyrics.enter` types text over the notes from the note `from` on, one syllable each in the order of their starts (then
  pitches): the text is split at spaces and after hyphens inside a word, so `hel-lo world _` is `hel-`, `lo`, `world`
  and an extender. It fails, changing nothing, if there are more syllables than notes. A note's language stays, its
  pronunciation goes. The result's `next` is the note after the last one that got a syllable, or null.
- `lyrics.clear` takes the lyrics from the notes named in `notes`, else from those that start from `from` up to `to`
  (ticks from the part's start, default all).
- `lyrics.get` (a query) returns `{note, position, typed, text, ...}` of those notes that have lyrics, in the order of
  their starts, for the same notes.

`note.add` and `note.set` take `lyric` as well, which is how editors copy notes with theirs.

The syllable is part of the note, so it moves with it, is copied with it by the clipboard, Duplicate and shared copies,
and stays through quantizing, which changes the timing only. Cut in two, a note keeps the syllable on its first
part and the rest holds it, as an extender. Glued, the first note's syllable stays. Everything is in the undo history
with the note.

### Files

The project file's GNUbase entry holds the lyrics as part of each note, as `note.add` takes them. A file without that
entry (or from before this) has none, since DAWproject has no place for lyrics; the notes load as they are.

A standard MIDI file has a note's syllable as a lyrics meta event (FF 05) at the note's start, typed as above:
`midiFile.export` writes them, and `midiFile.import` takes a lyrics event at the start of a note for its syllable, the
lowest note there without one (the export writes a chord's syllables by pitch, and the file's notes are read in the
order they end). Other lyrics events stay events of their own.

## In the UI

The key editor shows a note's syllable in its box (`.key-note-lyric`). The info line has a Lyric field for the selected
note: typing a syllable and Enter sets it; typing several, separated by spaces or hyphens, sets them over the notes
from the selected one on, and the selection moves to the note after the last, so typing goes on there. A blank field
takes the syllable away and keeps the note's language and pronunciation, as `lyrics.set` with empty text does.

## Tests

`tests/lyrics_tests.cpp` covers the commands, undo and redo, moving, copying, splitting, gluing and quantizing, the
project file with and without its GNUbase entry, and MIDI file export and import, with a chord's syllables of notes of
different lengths. `tests/keyeditor_ui_tests.cpp` types lyrics over several notes.
