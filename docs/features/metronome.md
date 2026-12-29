# Metronome and count-in

The click that follows the project's tempo and time signatures, pickup bars included, and the bars it counts in before a recording starts (#101, reference manual pp. 319-329). The code is in `src/engine/metronome`.

## Settings
- The settings belong to the project: they are saved with it (the `metronome` object of GNUbase's extra DAWproject
  entry) but changing them is no undo step. `metronome.get` returns them, `metronome.set` changes the fields it is given
  and leaves the others, `metronome.setPattern` sets or removes the click pattern of one time signature. Each change
  emits `metronome.changed` with all settings; a set that gives the settings the project has already changes nothing: no
  event, and the project doesn't count as modified.
- **The metronome switch** is the transport bar's (`transport.set` `metronome`, key C): it turns the click on. `whilePlaying` and `whileRecording` say when the click sounds then, segment by segment, so it follows punching in and out at the exact sample. A mixdown leaves the switch off.
- **Audio click** (`audio`): played through one or more output busses (`outputs`, the main mix if empty or if the chosen busses are gone) at `level` dB. The sounds are `beeps` (frequency and level per accent) or `samples` (an audio file and level per accent). A sample that can't be read plays its accent's beep instead; `metronome.set` rejects a new sample path that can't be read. Samples are decoded to mono, cut at 10 seconds and converted to the device's sample rate on the command thread, and decoded again at the next change to the project or the device after the file changed. Only the files and the rate the settings play stay decoded (`SoundLibrary::keepOnly`).
- **MIDI click** (`midi`): a note per accent (`notes`, with velocity) on MIDI `channel` 1–16, sent to the instrument
  channel `destination` or to the MIDI output port `port` (its key, as `channel.set` `midiPort` takes it,
  [midi-output.md](midi-output.md)): the two replace each other, and a call that gives a nonzero instrument and a
  nonempty port is refused. Destination 0 or null clears the instrument; combining it with an empty port disconnects the
  MIDI click. Zero lets Lua clear it without an explicit JSON null.
- **Accents and patterns**: there are four accents, 1 the strongest. A bar of a signature without its own pattern clicks once per beat of the signature, accent 1 on the first. A pattern (`patterns`, one per signature with a numerator up to 64) divides the bar into up to 64 equal clicks and gives each an accent 1–4 or 0 for silence, e.g. 6/8 as two clicks per bar or 7/8 as 2+2+3.
- **Count-in** (`countIn`): with `enabled`, `transport.record` from stop counts in `bars` 1–16 first, whether the switch is on or not; playing, and recording while playing, don't count in. It ends where playback starts, the pre-roll's start if there is one. Its `signature` is `start` (the signature and tempo where recording starts), `project` (the bars before where playback starts, as the project has them, with their tempo changes; it begins `bars` bars before the bar playback starts in and runs up to the start, so from a start within a bar it also counts that bar's first beats) or `custom` (`customSignature` at the tempo where recording starts).

## General setup and transport controls

The transport bar and transport panel have Activate Count-in beside Activate Metronome Click (reference manual p. 299).
It changes only `metronome.set` `countIn.enabled`; it leaves the click switch and the other count-in settings alone.
Both controls follow `metronome.changed` and read the settings again after a new project is loaded. Open Metronome Setup
beside them, or Transport > Metronome Setup, opens one modal dialog (`window.metronomeSetup`).

The General page (reference manual pp. 325-326) edits Activate Metronome Click, Use Audio Click, Use MIDI Click, Audio
Click Outputs, Click while Playing, Click while Recording, Click during Count-In, Number of Bars in Count-In and the
three count-in signature modes. Custom signatures have separate numerator and denominator fields. Selecting no explicit
audio output uses the main mix, as the engine does. The output list contains the project's output busses.

OK sends only fields edited since the dialog opened through `metronome.set` and `transport.set`. The engine validates
the metronome settings before the click switch is changed; an error keeps the dialog open and shows its reason. Cancel
discards edits. Untouched settings keep changes made by another client while the dialog is open. A new project closes
the dialog.

## Click Sounds

The Click Sounds tab (reference manual pp. 326-328) edits all four accents: MIDI note 0-127 and velocity 0-127, default
beep pitch in Hz and level in dB, and custom sample files with their levels. Use Default Sounds and Use Custom Sounds
choose the audio source; Audio Click Level adds an overall level in dB. The Sound fields accept typed paths or the
Choose Click Sound file picker. An empty field uses that accent's default beep. The file picker edits the draft only;
Cancel, closing the dialog or a new project prevents a late answer from changing another dialog.

MIDI Output Port / Instrument lists visible, connected output ports by their Studio Setup names and the project's
instrument channels. MIDI Output Channel is 1-16. Selecting a port replaces the instrument destination, and selecting an
instrument replaces the port. Not Connected clears both. A selected destination that is unavailable remains shown and is
kept unless the user changes it. The engine rejects an instrument removed after the dialog opened.

Both pages keep their edits when switching tabs. OK validates both before sending one metronome settings patch, then
changes the transport's click switch if edited. Unchanged numeric text keeps the original precision, including a MIDI
velocity more precise than its displayed integer; a typed velocity is divided by 127 for the engine. A changed accent
sends only its edited properties, preserving remote changes to the other properties and accents.

Start on Click Sounds auditions the dialog's draft, including the General page's audio and MIDI destinations. Stop, OK,
Cancel and closing the dialog end audition; a new project or a closed or reset audio device ends it too. Edits made
while auditioning update the sound without restarting its beat clock. Invalid edits show their error and leave the last
valid audition playing. Audition uses the tempo and signature at the cursor when Start is pressed, beginning with the
first beat of a bar, and keeps that tempo and signature until stopped. It runs while the transport stands or plays,
independently of the click switch and the playback, recording and count-in options.

Audition replaces the normal metronome click, including count-in clicks, until Stop restores it. It changes neither
project settings, revision or history nor the transport's cursor, playback, recording or click switch. This replacement
and draft isolation are GNUbase's own choice: the reference manual, pp. 326-327, only says to click Start to audition.
`metronome.audition` starts or updates audition with optional draft settings, or stops it; `metronome.auditionStatus`
reports whether it is enabled. `metronome.auditionChanged` announces changes. Mixdown uses its own render engine, so an
audition cannot enter the export or be interrupted by it.

## Click sound presets

Click Sound Presets on Click Sounds (reference manual p. 327) loads the four audio accents into the dialog's draft:
source, overall level, beep pitches and levels, and sample paths and levels. It keeps audio/MIDI activation, output
routing, MIDI notes and channel, count-in and patterns. Default Sounds is the protected factory preset, using the
engine's default beeps. Loading a preset updates a running audition without restarting its clock; OK applies the draft
and Cancel discards it. After loading, all sound fields belong to the selected preset, including fields left untouched
in the dialog.

Enter a name and Save to keep the draft sounds for other projects, replacing a user preset of the same name. Save and
Delete change the library immediately, independently of OK and Cancel. Deleting a preset keeps the current draft. The
factory preset cannot be overwritten or deleted. Save validates the values and checks that nonempty sample paths can be
read; samples are referenced, not copied into the library. Loading the library retains paths to unavailable samples so
that the dialog can repair them; audition and OK validate new paths before applying them.

`metronome.soundPresets` lists factory and user presets with their `settings`, plus the library's `file`, `readOnly` and
load `problems`. `metronome.saveSoundPreset` takes `name` and audio sound `settings`; omitted settings use defaults.
`metronome.removeSoundPreset` removes a user preset. Both announce `metronome.soundPresetsChanged` with the user's
preset names. A headless client loads sounds with `metronome.set` `audio` set to the preset's settings. The library uses
`RulePresets` and `settings::Store` in `metronome-sound-presets.json` in the user's settings folder: it survives project
replacement and application restarts, preserves concurrent saves and retains unreadable entries for newer versions. The
dialog reads the preset list when opened and after library changes; level edits use the cached draft without full
project reads.

## Click Patterns and the pattern library

Click Patterns in Metronome Setup (reference manual pp. 320-323, 329) edits one pattern per time signature. Clicks sets
1-64 equally spaced clicks per bar; the grid selects accent 1-4 or Mute for each click. Increasing the count adds accent
2 clicks, and decreasing it removes trailing clicks. Selecting a library pattern copies it into the draft. Switching
signatures keeps each signature's edits. OK applies edited patterns through `metronome.setPattern`, preserving other
signatures changed remotely. Cancel discards the project draft. A running Click Sounds audition follows pattern edits
for its signature without changing the project.

Add Signature creates a library group for numerator 1-64 and denominator 1, 2, 4, 8 or 16. Each new group starts with
Default: one click per beat, accent 1 followed by accent 2. New adds a uniquely named Untitled pattern with that shape.
Save stores the current draft under its name, replacing a pattern of that name in this signature. Rename rejects a name
already used in the signature; Delete keeps the current draft. These library actions take effect immediately and survive
Cancel. Factory patterns can also be edited, renamed and deleted; an emptied group stays empty after restart.

`metronome.patternLibrary` returns `signatures`, each with `numerator`, `denominator` and named `patterns` containing
`accents`, plus `file`, `readOnly` and load `problems`. `metronome.addPatternSignature`, `metronome.savePatternPreset`,
`metronome.renamePatternPreset` and `metronome.removePatternPreset` edit only the library and announce
`metronome.patternLibraryChanged`. Names are unique within a signature. The library uses `settings::Store` in
`metronome-patterns.json` in the user's settings folder, preserving concurrent saves and unreadable entries. The dialog
caches project settings and reads the library after library changes, without full project reads on level edits.

## New-project pattern defaults

In Metronome Setup, Click Patterns > Default for New Projects selects a library pattern for the current time signature
(reference manual p. 329). This changes the shared library immediately and survives Cancel, without changing the current
project, its draft patterns, history or transport. Standard (one click per beat) clears the selection and uses accent 1
on the first beat and accent 2 on the others.

An empty new project copies the selected patterns for all signatures, including signatures added to that project later.
The engine's first empty project uses them too. Once copied, project patterns are independent of later library changes.
Opening a saved project or creating one from a template keeps that file's own patterns. No project hub changes are
required.

Renaming a selected pattern keeps it selected; saving over it changes its sound in future projects. Removing it restores
the standard one-click-per-beat pattern for future projects. The default selector follows library changes without
replacing the dialog's current draft. An unreadable pattern cannot become a default, and unreadable entries remain in
the file.

`metronome.setDefaultPattern` selects `name` for `numerator` and `denominator`; an empty name or null restores the
standard pattern. It announces `metronome.patternLibraryChanged`. Each signature returned by `metronome.patternLibrary`
includes `default`, the selected pattern's name or null for the standard fallback. A library from an earlier version
uses its named Default pattern until a different selection is made. Selection, replacement, rename and deletion use the
same atomic library update, preserving concurrent edits.

## Signature-event patterns

Each time signature event can own a `clickPattern`: 1-64 equally spaced clicks per bar, each with accent 1-4 or 0 for
silence (reference manual pp. 163, 322, 1468-1470). `signature.add` accepts it when adding or replacing an event, and
`signature.set` accepts it for each event named by its bar. Leaving the field out preserves an existing event's pattern.
An empty array resets that event to the project-wide pattern for its signature, or the standard one-click-per-beat
pattern if there is none. Events with equal signatures can have different patterns.

Event patterns are project data: editing them is one undo step per command, like other signature-event edits, and the
signature track's lock protects them. Moving or removing an event moves or removes its pattern; undo restores both.
Reading an event's `clickPattern` and assigning it to another copies the values independently. Project-wide metronome
settings and patterns retain their existing non-undo behavior.

Playback uses the owning event's pattern until the next event, which can inherit the project-wide pattern again. A
count-in using Time Signature at Record Start repeats the pattern of the event in force at the recording start, even
when pre-roll starts in a different event. A count-in using the project position follows each event on its project
timeline; a custom-signature count-in keeps the project-wide pattern. Audition still plays only the dialog's draft
settings.

The native project entry saves nonempty event patterns with their signature events; older files inherit the project-wide
pattern. The standard DAWproject signature points have no pattern field. Process Bars preserves patterns on events it
moves and on the signature it restores after the changed range; a new event starts without an override, while changing
an existing event's signature keeps its pattern. The immutable signature map retains the accent vectors, which the audio
thread reads without allocation or locking.

MIDI-file imports preserve the patterns and explicit boundaries of native signature events they keep before the import
position and after the file's end. The signature restored at the file's end takes the pattern in force there. An
unchanged signature at the import position keeps its pattern, so an import that changes no signature events still works
while the signature track is locked.

## Transport pattern controls

Show Click Pattern in the transport bar or panel's section setup to reveal its optional pattern field (reference manual
pp. 299, 320-323). It shows the time signature at the project cursor and its number of clicks, following locates,
playback, signature edits and changes made by another client. Signatures longer than 64 beats show their beat count but
cannot open the editor, matching the engine's pattern limit.

Click the field to open the compact Click Pattern Editor. Clicks sets 1-64 equal clicks per bar; select accent 1-4 or
Mute for each click. Changes apply immediately through `metronome.setPattern`, without an undo step, and affect every
occurrence of that signature. The pattern menu lists the library entries for this signature; selecting one applies it. A
signature not yet in the library offers its factory Default pattern; an explicitly emptied library group stays empty.
Store Pattern saves the current pattern under a unique Untitled name in the shared library. Rename it in Metronome
Setup's Click Patterns page. Close, Escape or clicking outside dismisses the editor; changing to another signature or
replacing the project closes it too. Existing click activation, sounds, routing and transport state stay as they were.
The controls cache metronome settings and use the transport's cached time maps, without full project reads on pattern or
level edits. The compact layout fits a 1024x600 window and scrolls in shorter windows.

The editor shows the pattern at the cursor (reference manual p. 322): when the signature event in force there has a
pattern of its own, it edits that event's pattern through `signature.set` `clickPattern`, one undo step per edit, and
its heading names the event's bar; otherwise it edits the signature's pattern for the whole project. Moving the cursor
to another event with a pattern of its own, or from one to an event without, closes the editor like a change of
signature. The open editor takes its accents again from what it edits after every metronome or project answer or
event, so an undo, a refused edit or another client's change shows there and the next edit starts from it.

The editor is `ui::ClickPatternEditor` (`src/ui/clickpatterneditor.h`), which the signature track also opens on a
time signature event, from the plus sign that Show Click Patterns shows (p. 322,
[signature-track.md](signature-track.md)); there it always edits the event's own pattern.

## The signature track's Inspector and the info line

With a signature track, the signature track's Inspector (reference manual pp. 163, 183, 321) lists every time signature
event: its bar, its signature and the click pattern it clicks, its own or else the project's for its signature, else
the default one. A double click on a pattern opens the Click Pattern Editor on that event's own pattern, initialized
with the pattern it clicks; an edit gives the event a pattern of its own, one `signature.set` and undo step each, which
Lock refuses. The list follows the project, undo, other clients and `metronome.changed`, and the open editor takes the
event's accents again after any of them, closing when its event goes or gets another signature.

The info line shows the first selected time signature event in timeline order while time signature events are selected
(pp. 163, 321): its signature as Sign., its bar as Bar and the click pattern it clicks. A click on the pattern opens
the same editor on that event, editing its own pattern. The editor closes when another event shows or none does. The
project window selects one kind of object at a time, so selecting an event, a marker or an arranger event gives the
info line back to it.

Both use `ui::ClickPatternEditor`, as the transport bar and the lane's plus signs do, and show the patterns from the
project's signature events and `metronome.get` patterns.

## Grid line emphasis

Use Metronome Click Pattern Level for Grid Line Emphasis in the project window's, key editor's and drum editor's ruler
  context menus (reference manual p. 320) turns the snap setting `clickPatternEmphasis` on or off. While it is on, the
  event display and the key and drum editors' note display and controller lanes draw the grid lines that fall on a
  metronome click in the brightness of the click's accent, from the same patterns the metronome plays: the signature
  event's own, the signature's or the default one ([snap.md](snap.md)). Muted clicks and lines between clicks stay
  plain. `engine::metronome::patternTable` compiles the project's patterns for the audio thread and the display alike.

## Checks

`tests/metronome_ui_tests.cpp` drives the real app through the automation API: the bar and panel's count-in switches
following one another and a new project, opening setup from the panel, General settings and audio output routing, custom
and project signatures, unchanged sounds and patterns, cancellation, invalid count-in settings, untouched remote edits,
opening from the Transport menu, a single dialog keeping its edits and closing on a new project. Click Sounds tests
cover all four accents, switching pages and sources, file picking and clearing, cancelled and late picker answers,
output aliases and hidden/input ports, port/instrument/disconnected destinations, unavailable routes, a removed
instrument, validation across both pages, preserved precision, remote accent edits and Cancel. Audition tests cover
Start, Stop, live edits, sample picking and invalid drafts, unchanged project and transport settings, closing through
OK, Cancel and a new project, and the absence of full project reads during level edits. `tests/metronome_tests.cpp`
covers a metronome.set or metronome.setPattern with the settings the project has already leaving the revision, the
history and the events alone, the engine's settings, persistence, the signature-change audio golden, deterministic
clicks, count-ins, MIDI destinations, audio outputs, sample sounds, pickup bars and playback/recording options. It also
checks destination 0 through the command registry and Lua, draft audition with a stopped or playing transport,
replacement and restoration of normal and count-in clicks, the cursor's tempo and signature, deterministic timing across
block sizes and differing sample rates, preserved project and transport state, invalid drafts, project and device
replacement, draft samples and outputs, and MIDI routing and note release. Mixdown tests check that audition stays out
of exports and keeps running. `tests/midioutput_tests.cpp` checks draft ports and releasing only owned notes on
rerouting and Stop. `tests/rtcheck_tests.cpp` checks audition, draft updates and restoration without allocations or
locks on the audio thread. Preset tests cover four-accent normalization, protected factory sounds, value and file
validation, replacement and deletion, unchanged project/history/transport state, restart and concurrent saves, retained
unreadable entries, draft loading and edits back to original values, Cancel, escaped names, preserved MIDI settings and
live audition. Pattern library tests cover signature groups, accent and count validation, replacing and renaming
presets, editable factory patterns, deletion, unchanged project/history/transport state, restart, concurrent saves and
retained unreadable entries. Click Patterns UI tests cover count and accent edits, mute, escaped preset names, loading,
saving through Cancel, signature creation, renaming and deletion, invalid drafts, drafts across signatures, live
audition and preserving remote edits to other signatures. Transport pattern tests run at 1024x600 and 1024x684, checking
cursor following, count/accent/mute edits that change engine state, invalid counts, saved and loaded presets, preserved
sounds/history/transport, project replacement and the panel editor. Optional-section centring is checked with Click
Pattern hidden and shown at widths of 800, 900 and 1000 pixels.

A transport pattern test edits a signature event's own pattern in one undo step, leaving the project-wide patterns,
  shows it again after an undo and a metronome settings change, and closes the editor when the cursor reaches an event
  without one. `tests/eventediting_tests.cpp` checks grid line emphasis with the default pattern, a project pattern with
  a muted click on the beat and quantize grids, a signature event's own pattern and turning it off;
  `tests/uiapp_tests.cpp` the ruler context menu's item, also following another client, without an undo step;
  `tests/editortimeline_ui_tests.cpp` the key and drum editors' ruler menu item and grid line emphasis in their note
  display and controller lanes, from the default pattern, a pattern with a muted click, another client's change and the
  rows of their own snaps; `tests/snap_tests.cpp` the setting saved with the project and refused when it isn't a
  boolean.

Signature track Inspector and info line tests open the Click Pattern Editor on an event from its pattern row and
from the info line, edit the event's own pattern in one undo step, keep the project-wide patterns, follow undo, show
an inherited pattern, and close on deselecting the event.

Default-pattern tests cover project and transport isolation, snapshotting all signatures, existing project files and
templates, initial projects after restart, concurrent library changes, invalid selections, rename, replacement, removal
and the standard fallback. The UI test selects, renames and deletes defaults at 1024x600 and 1024x684 and verifies the
unchanged draft, persistence through Cancel and the patterns of a new project.

Signature-event pattern tests cover independent values in equal signatures, one-step undo/redo, copying, moving,
resetting and deleting events, preserved project-wide settings, atomic validation and Lock, native save/load and invalid
files, and Process Bars. Audio tests check deterministic click frames across block sizes and equal-signature events,
event inheritance, record-start count-ins with pre-roll, project-position count-ins and custom count-ins. The RT checker
covers event-pattern playback and count-ins.

`tests/midifileimport_tests.cpp` checks event patterns across an import, equal-signature events with different and
identical patterns, restoration at the file's end, unchanged imports with Lock at and between native events, an import
ending on a repeated event, a matching non-default signature, and undo/redo.

## Processing
- The metronome is a built-in processor (`Metronome`), added to the graph as its last node, so that the switch turns the click on without a rebuild. Its mono output goes to the chosen output busses, its events to the destination instrument channel, so busses sum it in their fixed order like every other input.
- The command thread compiles the settings into a `ClickConfig` (sounds with their level, patterns, tempo and signature maps) and publishes it to the audio thread; it compiles again only when the settings, the tempo or signature map, a sample rate or a sample file changed.
- `clicksIn` (`clicks.h`) lists the clicks within a range of samples: bar by bar, each bar divided into its pattern's clicks at exact tick positions, converted to samples with the same rounding as the tempo map. The clicks of a block don't depend on where blocks start, so the click is the same for every block size and thread count.
- Eight voices play the audio click; a new click takes a free voice or the one that started first. The voices are rendered one after another into the output, so the sum is the same every time. A MIDI click note lasts 50 ms; a new click ends the note before. If `metronome.set` sends the MIDI click elsewhere or turns it off while its note is on, the instrument it played on ends the note when the audio thread starts the new graph, as for a MIDI track that leaves an instrument (`InstrumentChannel::releaseNotesOf`).

## Count-in in the transport
- `transport.record` from stop hands the transport a `graph::CountIn`: its length in samples, and how its clicks are placed (on the project timeline before the start, or in one tempo and signature). The transport then counts in instead of playing: `TransportBlock` carries the count-in frames and its position, and the metronome clicks them. Playback and recording start at the exact sample the count-in ends, within the block, as `transport.record` from stop starts them. `TransportBlock::click` carries the switch.
- Meanwhile `transport.get` reports `countingIn` and playing, and recording if recording starts where playback starts: it doesn't change when the count-in ends, only when a pre-roll after it reaches the record start. The audio thread publishes counting in as a third state bit, which the command thread predicts as it does playing and recording.
- Stopping, `transport.record` false or toggling record ends the count-in at once and leaves the cursor where it was; Lock Record doesn't keep it from stopping, as nothing is recorded yet. A locate, or new transport settings that move where playback starts (a pre-roll, the start mode), start the count-in again from there, so it still ends on that bar line; if the audio thread ended it before the command thread learned so, the playing transport ignores that new count-in instead of taking it as a punch in (`Transport::apply`). `transport.record` and `transport.play` change nothing while it counts in. A mixdown waits until it has ended, like a recording.
- While counting in, the playback streams are cued where playback will start, as for a stopped transport (`Transport::countInStart`), so audio plays from the first sample after the count-in, pre-roll included. A count-in that a locate or new settings start again isn't cued on the command thread: the cue thread follows its new start, so one that already ended on the audio thread keeps the voices of the streams that play. A locate's exact cue keeps the voices where a count-in, or a start that is on its way, will play from (`CueState::playsOn`).
- Changing the count-in settings while a count-in runs neither ends nor restarts it; it counts in as it began.
- Frames of a block before playback starts are stopped for plugins (a stopped transport segment first) and `-1` for the `positionProbe`.
