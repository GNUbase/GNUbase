# String table, media library scans and Control Room panel

Three accepted branches, merged one after the other with plain merge commits: the string table's last night batch
(#52), the media library's scans and the media browser's settings (#196), and the Control Room panel's remaining
controls (#191). Nothing in them changed while merging; the only conflicts were the color menu's two new UI tests and
the German string table's order, where both sides' entries stayed.

## #52: the text the UI built in C++ comes from the string table

The inspector, the info line, the list editor, the sample and the audio part editors, the controller lanes, the pool
panel, the MIDI editors' toolbar and part menus, the in-place editor's part controls, the file and folder dialogs the
OS shows, and the panels' undo step names (the chord pads', the drum machine's, the sampler's and its envelope edits')
now take their text from `resources/strings/en.json` and `de.json`. The last batch found the text that C++ still wrote
as English literals: the time signature lane's click pattern questions and the plus sign's tooltip, the color menu's
reset item, the notices after a save that left media files out and after an export that left tracks or files out
(the file and track names are user data), the safe start mode's questions, the exported key command assignments
document, and the ADM authoring window. Undo step names, the notices and the exported document are covered by tests
that check their text against the table, and the new UI tests for the color menu, the click patterns, the notices, the
key command assignments and the ADM window run in pseudo mode where the text is what the table holds.

The safe start mode comes before the engine and the UI, so `windowed.cpp` reads the table where it found the resources
and passes its texts to the OS's message boxes; without resources, or with a catalog that can't be read, they stay
English. `docs/features/localization.md` lists what migrated and what stays English.

Not in this PR:
- The Modulators tab, whose modulator types, parameters and choices are the engine's text and still need the audit's
  user-data marks.
- The messages that the project files show around a failure, and how engine errors are presented.
- The pattern editor's panel undo step names, the steps the engine names itself from a lone command's name, and
  command descriptions, which stay English.
- The language preference is not read before the safe start mode's questions, so those are English in every language.

## #196: a scan waits for the transport, reads unknown file types and the browser keeps its folders

A scan never reads a folder while the transport plays, counts in or records, as the reference does not: it asks before
each file, while it walks the folders and while it reads them, and goes on once the transport stops. While it waits,
`job.get` and `job.list` report `waiting`, whose `detail` says what for, and the media rack's message line says so.
`Engine::transportRunning` is where the scan looks, without a command and without waiting.

`mediaLibrary.scan` takes `unknownTypes` (Scan Unknown File Types, p. 807): a file whose extension names no media type
is tried as audio and then as MIDI, and only what can be read joins the library; a file that can't be recognized is
left out without counting as `unreadable`. Since `midifile::load` reads a whole file, a scan looks at the first twelve
bytes of such a file first — `MThd`, or `RIFF` with the form type `RMID` — so a disk image, a video or a SoundFont of
a gigabyte or more is left alone instead of filling the memory.

`mediaLibrary.browse` reports `containsScanned` for a folder that a scanned one is in, which is how the File Browser
leads to a scanned folder that isn't a favorite. The media rack walks the places it was at with Back and Forward,
asks for a name before it adds a favorite, and adds one from a folder's row in the browser and reads that folder
again. Its settings gain Hide Folders That Are Not Scanned, which leaves out the folders no scan covers while those
around a scanned one stay, and Scan Unknown File Types, off at first, which every scan the rack starts obeys.
`docs/features/media-library.md`, `media-rack.md` and `architecture.md` describe all of it.

Not in this PR:
- Attributes written into the files and read from them, with write protection and pending tags (p. 799).
- Volume databases on external drives (pp. 804-806).
- The media browser's other settings (pp. 806-807).

## #191: the Control Room panel sets the rest of its controls

The panel now sets the control room channel's click level and pan, its dim volume and its reference level, the latter
with Ref (`#room-panel-reference`, p. 527), which sets the level to the reference level. It sets the AFL/PFL listen
mode and the listen bus's level and dim, which are the user settings `audio.listenLevel` and `audio.listenDim` rather
than the control room's, so the panel writes them with `settings.set` and follows them through `settings.changed`. It
has a Monitors section that selects the monitor the control room channel plays on and the downmix preset it plays, by
number. The phones and the cue channels gain their click's level and pan, a cue channel its talkback level, and a
section per external input and one for the talkback their Input Gain and Phase; the talkback's also has Talk, Dim Cues
and the talk dim. Talk is a switch here where the window's latches on a click and is momentary while held, and its
tooltip says so.

All of it goes through `controlRoom.set` and `controlRoom.setChannel` as before, a level's steps without saving them
and its last one saving them when the drag ends. `docs/features/control-room.md` says what the panel does and what it
leaves to the window.

Not in this PR:
- Inserts of the control room's channels and the presets that save them (pp. 528-530).
- Recording an external input or the talkback as a track's input (p. 522), and cue send automation.
- The reference's Use Reference Level switch: Ref sets the level once instead of keeping it there.
- The downmix presets' Add and Remove with the preset's output configuration and levels, the cue mix context menu,
  Auto Disable Talkback (pp. 522, 528), the monitors' and the phones' Input Gain and Phase (pp. 521, 529-530), and the
  Talk button's momentary mode, which a held click gives in the window.

Part of #52
Part of #196
Part of #191
