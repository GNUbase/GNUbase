# Articulation maps

Articulation maps (#175, reference manual pp. 1262-1292) say which articulations a track's notes have and how the
instrument plays them: each note plays the sound slot of its articulations, which sends the instrument the output
events that switch it to that sound and changes the note as the slot's MIDI modifiers say.

## In the engine

**Articulation maps** (`src/engine/midi/articulationmaps.h`) are part of the project (`Project::articulationMaps`):
`project.get` lists them as `articulationMaps`, they are saved in the project's GNUbase entry, and changing them is an
undo step. A new project has none.

| Map field | What it is | Reference |
|---|---|---|
| `name` | The map's name | p. 1267 |
| `groups` | The mutual exclusion groups' names, the first the most important; at least one | pp. 1278-1279, 1283 |
| `articulations` | `{name, type, group}` and what it shows, its category, its playback technique, its alias and its fallback (below) | pp. 1262, 1276-1279 |
| `slots` | The sound slots, the first the default slot (below) | pp. 1268-1272 |
| `remoteTrigger` | `keySwitch` or `programChange`: what selects slots from the MIDI input | p. 1268 |
| `latch` | A key switch's slot stays after the key's release; off: the default slot comes back | p. 1268 |

| Articulation field | What it is | Reference |
|---|---|---|
| `name`, `type`, `group` | Its name, unique in the map, a `direction` (the default) or an `attribute`, and the index of its group | pp. 1262, 1279 |
| `display`, `symbol` | `text` (the default) or `symbol`, and what it shows in place of its name: the text, or the id of a symbol `resources/icons` draws | pp. 1269, 1277 |
| `category` | What the combinations list sorts it into, or empty for none | p. 1276 |
| `playbackTechnique` | What it means musically: one of the common techniques `midi::articulationTechniques` ships (`pizzicato`, `tremolo`, `staccato`, `sulTasto`, ...) or a name of the user's own, which the maps of other instruments share, so that articulations that play the same thing match; empty for none, where the articulation's name is its technique | p. 1277 |
| `alias` | The name of another articulation of the same map, whose sound mapping applies to this articulation as well; empty for none | p. 1277 |
| `fallback` | A playback technique, which plays where the map has nothing for this articulation's own; empty for none | p. 1278 |

An `alias` must name another articulation of the map, else the engine refuses the change. A `fallback` is a technique and
is taken as one: an articulation of the map that has it plays, and one that doesn't leaves it without a match. A
technique is found by `playbackTechnique`, else by the articulation's name, since a preset articulation's technique is
its name.

**The order a sound slot is looked up in** for a note's articulation (`midi::soundSlots`, p. 1277; the manual doesn't
describe it): a slot with the articulation itself, then one with the articulation its `alias` names, then one with an
articulation of the map of the articulation's own technique, then one with an articulation of its `fallback`'s technique
and that one's `alias`; with none of them, what the closest match finds. Each articulation is looked up once, so that a
loop of aliases ends. The candidates are resolved when the sequence is built, never on an audio thread, and each group's
articulation is resolved before the slot is chosen by the groups' importance, as before.

**A note's articulation keeps its technique** (`Note::articulationTechniques`, `midi::keepTechniques`): `note.add` and
`note.set` record the technique the track's map gives each of the note's articulations, and the note saves it with the
project. A map that doesn't know an articulation's name plays the articulation of that technique instead, so that a
"pizz" of a new map plays what a "Pizzicato" of the old one played, and a note whose map is gone keeps its meaning.

| Slot field | What it is | Reference |
|---|---|---|
| `name`, `color` | The slot's name and color (`#rrggbb` or empty) | p. 1269 |
| `articulations` | The articulations it plays, by name, at most one of each group | p. 1269 |
| `trigger` | The remote trigger: a key or a program, 0-127, or `null` | pp. 1269, 1282 |
| `outputs` | The output mapping: `{status, data1, data2, off}`, `status` `note` (a key switch), `controller`, `program` or `attribute` (a MIDI 2.0 note-on attribute of the orchestral articulation profile: `data1` its type 16-31, `data2` its 16-bit data; sent on every note the slot plays, at most one per slot, `off` false); `off` events go when the slot ends, the others when it starts | pp. 1270-1271, #1862 |
| `channel` | 0-15, the channel the notes play on, or `null` for their own | p. 1271 |
| `length`, `velocity` | Percent of the notes' length and velocity, 1-1000 | pp. 1271-1272 |
| `transpose` | Semitones | p. 1271 |
| `addOn` | An add-on slot (#1113): its output events go besides the slot of the other groups; not the default slot; its MIDI modifiers do nothing | pp. 1272, 1281 |
| `attack` | Attack Compensation: ms 0-1000 the notes start earlier | p. 1271 |
| `separation` | Ms 0-1000 the output events go before the notes; 0: the key switches one sample before, the others with the note | p. 1271 |
| `minPitch`, `maxPitch` | The range the notes' pitch is kept in, after `transpose` | p. 1272 |
| `minVelocity`, `maxVelocity` | The range (1-127) the notes' velocity is kept in, after `velocity` | p. 1272 |

| Command | What it does | Reference |
|---|---|---|
| `articulationMap.add` | Add Map (New Map with Group 1) or Duplicate Map (`copy`), with the settings given; Import Key Switches with `keySwitches`, a track (below) | pp. 1267, 1280, 1284 |
| `articulationMap.set` | Changes a map; `articulations` and `slots` replace the whole lists | pp. 1268-1279 |
| `articulationMap.remove` | Removes a map; the tracks that used it have none | p. 1267 |
| `articulationMap.export` | Saves a map as an articulation map file (`.articulationmap`) | p. 1292 |
| `articulationMap.import` | Loads an articulation map file into the project as a new map | p. 1283 |
| `articulationMap.soundSlots` | The sound slot each note of a part plays (`midi::soundSlots`), the sound slots lane's, for MCP and Lua clients | p. 1287 |
| `articulationMap.remoteTriggers` | The remote triggers at once (#1113): Transpose All (`transpose` by `semitones`, with `allMaps` of every map, one undo step), Reassign All (`reassign` from `start` on the `keys` `all`, `white` or `black`, `skipFirst`: the first slot keeps its trigger, which no other slot gets) and Remove All (`remove`); `semitones` is -127 to 127 | pp. 1273-1275 |
| `track.set articulationMap` | The map of a MIDI or instrument track, 0 for none | p. 1286 |
| `articulationMap.setTriggerMode` | The Remote Trigger Mode and the Latch Mode of several maps at once (`maps` of their ids, `remoteTrigger` and `latch`), as the setup's list selects them; one undo step, and a map that is gone refuses the whole change | p. 1268 |

They emit `articulationMap.added`, `articulationMap.changed` and `articulationMap.removed` with the map (its id for
removed).

- **Import Key Switches** (`articulationMap.add` `keySwitches`, p. 1284). The instrument of a MIDI or instrument track
  (a MIDI track's: the instrument track's it plays) reports the key switches of its preset through the plugin
  wrapper's `KeySwitches` extension ([plugin-api.md](../plugin-api.md#gnubase-extensions)): a name and a key each.
  Each becomes a direction of the first group and a sound slot with its name and that articulation, the key as its
  remote trigger and a note on the key at velocity 100 as its output mapping; a name that comes twice is one
  direction. A plugin instrument is asked when the command runs, so they are those of the preset it has then, also
  through its host process (#1988). An instrument that reports none or isn't running, or a track without one, is
  refused. Of the built-in instruments, only
  the test synth has key switches, Sustain (C-2) and Staccato (C#-2), for the tests; they play like other notes.

- **Renaming and removing articulations** (`articulationMap.set`). An articulation renamed at its place in the list
  (a list as long as before, its old name gone, the new one not the map's before), as the setup renames them, is
  renamed in the parts of the tracks that use the map, their shared copies and other track versions: their
  directions and the notes' attributes. One that is left out is removed from them. Both are part of the map's undo
  step.

- **Articulations in parts** (pp. 1287-1291). A direction is a controller event of the type `articulation`
  (`controller.add`, `controller.set`) with the direction's name; with `reset` it ends the directions of its group
  instead (p. 1289). Directions are part of the part's controller events, so they move, copy, split, glue and undo
  with them; they play nothing themselves and MIDI files and DAWproject leave them out. Attributes are the notes'
  `articulations` (`note.add`, `note.set`), by name. Names that aren't the map's articulations play nothing (p. 1291).
- **Choosing an attribute for notes** (`note.setArticulation`, #3381, p. 1290). The editors' Articulations menus and
  the info line's field set an attribute on the notes they name, in place of the attribute of its group, or take it
  away with `on` false; a name the map doesn't have as an attribute comes and goes alone. The command reads the
  notes itself, so a view whose copy of the project is behind changes nothing but which way the choice goes, and it
  is one undo step. `ui::toggleAttribute` does the same for a copy a view already has.
- **Text, symbols and categories** (#3381, pp. 1269, 1276-1277). An articulation shows its name, a text of its own or
  one of the symbols the artwork draws, which `display` says: `text`, the default, where `symbol` is the text, or
  `symbol`, where `symbol` is the id of one of `midi::articulationSymbols()`, which names
  `resources/icons/articulation-<id>.svg`: staccato, staccatissimo, accent, marcato, tenuto, fermata, trill, mordent,
  turn, glissando, down-bow, up-bow, harmonic and stopped. A symbol that isn't one of them is refused, and an empty
  `symbol` shows the name in both. It is sorted into the category `category`, a text of the user's. All of them are
  `articulationMap.set`, saved with the map, exported and imported back, left out of the map's JSON where text, empty
  and none, so that older maps load as they were, and none changes what plays. What an articulation shows is drawn in
  one place, `ui::shownArticulation`: the Articulations lane's labels and a collapsed group's rows, and the editors'
  Articulations menus, the info line's, the key editor's and the list editor's, show it beside the name, which stays
  the tooltip, as the setup's combinations and its articulations list do. The setup's row has a control for each, the
  text to type and the symbols to choose among, and the display shows one of them: the hidden one changes nothing,
  since only the one the display shows says what the user typed.
- **Muted articulations** (#1684, p. 1289). A direction with `muted` (`controller.add`, `controller.set`; other
  controller events have it too, #719) and the attributes in a note's `mutedArticulations` (`note.add`, `note.set`: only
  attributes the note has, each once, and an attribute that goes is no longer muted; a loaded project's too, #1762)
  are muted: they select no sound slot, so they play no output events and change no note, as if they weren't there. A
  muted direction ends no direction before it, and Merge MIDI in Loop doesn't take it as in effect, though it copies it,
  muted. Renaming an attribute renames its mute too. `project.get` lists them only where they are muted, and the project
  saves them.
- **Playback** (`src/engine/document/rendersnapshot.cpp`). Each note of a track with a map plays a sound slot
  (`midi::soundSlots`): of each group, its attribute or else the direction in effect at its start; the slot with
  exactly those articulations, else the slot that has those of the more important groups, then the fewest others,
  then the first: with no match the default slot (pp. 1262, 1278). A slot with the note's articulation plays it before
  one with the articulation its alias names, which plays it before one of the same technique, then one of its fallback's
  technique (pp. 1277-1278, above). Where a note's slot differs from the last one its
  track sent, across the track's parts in the order the notes play in, earlier by their slots' Attack Compensation
  (and at the track's first note), the off events
  of that slot and the new slot's on events play (#1491): controller and program changes where the note starts, key
  switches for one sample just before it, and at one sample before the notes that start there, whatever their pitch (at
  the project's start a key switch can't come a sample before), in the order the track sends them, so that the
  instrument ends in the slot the track sent last where notes of several slots start together (#1521). Key switches,
  also those of remote triggers, go past the track's MIDI inserts, which would make chords of them or arpeggiate them
  (#3199). Notes that don't
  play (their probability, a muted drum sound) select no slot and send no output events. Where playback starts or jumps,
  the controller and program changes are chased like any others, and with note chasing (`midi.chaseNotes`) the last key
  switch of each pitch before the position plays again there for a sample, in their order, before the notes. The
  controller and program changes are the track's, not the part's of the note that sent them (`g_soundSlotPart`): with
  the chase limited to the parts under the position (`midi.chaseBeyondParts` off) they are chased all the same, also
  between parts, so a part that continues the slot of the part before it has that slot after a jump (#1521). Key
  switches are notes: without note chasing, and for a MIDI track heard again after it was soloed out or disabled, which
  chases no notes, a part that continues the slot of the part before it doesn't send its key switch again, as no note of
  it sends a slot the track has sent. The slot's channel, transpose, velocity and length apply to the note before the
  track's MIDI modifiers. Merge MIDI in Loop (`midi.merge`) starts the new part with the directions of each group in
  effect where the range starts, and where a part starts later in the range it adds a reset of each group of that part's
  track's map in which a direction is in effect there in the new part, as playback starts each part with the default
  slot, so that its notes play the same slots. Where merge makes more than one new part (#1240), each of them gets these
  directions and resets; as playback sends the output events across a track's parts, the new parts send the key switches
  the source parts did, also where they lie over each other across the range. A new track for the merged part gets the
  map of the first merged track that has one. The directions of several tracks with maps share the new part's one lane,
  so they can't all keep their slots: a direction of one track's part also selects the slots of the other tracks' notes
  after it, and the reset where another track's part starts ends it, even where its own part still plays.
- **MIDI 2.0 articulation attributes** (#1862). A sound slot's `attribute` output sends the orchestral articulation
  profile's note-on attribute (type 0x10-0x1F, 16-bit data: subclass bits 15-12, variation 11-8, direction 7-6, reset
  round robin bit 3, string bits 2-0) with every note the slot plays, as a plugin API `NoteOn` event's attribute. The
  CLAP adapter sends it as a MIDI 2.0 note-on packet where the plugin's note port supports the MIDI 2.0 dialect; the
  VST3 adapter sends VST 3's integer note expression (`kMidi2NoteOnAttributeStart` plus the type) for the voice's id.
  MIDI 1.0 outputs keep playing the map's key switches and controllers as before; the attribute output sends nothing
  where the slot changes. A slot may have one attribute output; `off` must be false.
- **Incoming articulation attributes** (#1862, #2777). A note with a MIDI 2.0 note-on attribute (`midi.inject`'s
  message `attribute`, a MIDI 2.0 input port's note-on, or the MIDI 2.0 note-on packet of a plugin output) selects the
  sound slot whose attribute output sends that type and data. A MIDI 2.0 input port carries the attribute in
  `audio::MidiMessage` through the port path; live monitoring plays the note with that slot's MIDI modifiers, and an
  attribute no slot sends plays as a plain note. `recording.add` takes the slot's attribute articulations onto the note,
  and its direction articulations as directions from the note's start to its end.
- **Add-on slots and the other MIDI modifiers** (#1113, pp. 1271-1272, 1281). A note plays the best slot that isn't an
  add-on, as above, and besides it each add-on slot whose articulations are all in effect for it
  (`midi::addOnSlots`): where the add-ons differ from those of the note before, the off events of those that end and
  the on events of those that start go after the slot's own, on the channel of the note, the off events on the channel
  the on events went to; where the notes go to another channel (a slot's `channel`), an add-on that stays goes off
  there and on again on the new channel (#1667). On a track without a MIDI channel, where the notes keep their own
  channels, the notes of each of their own channels are a line of their own, with the slot and add-ons last sent for
  them (#1744): where notes on several channels sound together, a chord from MPE input or two hands on two channels,
  each channel gets the on events of its notes' slot and add-ons, and none the off events because a note on another
  channel plays another slot. Only a slot's own channel moves a line to another channel, with the off events of its slot
  and add-ons on the one it leaves (#1718). Each channel the notes play on keeps what went out there last: where lines
  meet on one through slots with a channel of their own, a note whose slot or add-ons differ from those sent there for
  another line sends its own again, after the off events of the others. An add-on slot's own MIDI modifiers do nothing:
  the notes play with those of their slot, and the setup shows none for it. The sound slots lane and
  `articulationMap.soundSlots` show the slot, not the add-ons. Attack Compensation starts a note earlier by its slot's
  `attack`, with its end, its expression and its slot's output events; its slot's `separation` sends the output events,
  key switches, controller and program changes, that much before that (with 0 the key switches one sample before, the
  others with the note), but after the start of the note before, so that note keeps its own slot (#1667). The pitch and
  velocity ranges keep the note's pitch and velocity in them after the slot's transpose and velocity, also for the notes
  played into the track. A remote trigger of an add-on slot in a recording adds the directions of its own groups only,
  and their resets where its key is released without latch, in the groups no later trigger took; its attributes go to
  the notes that start while it is selected, until a trigger of another slot with an articulation of its groups, an
  add-on slot or not, which takes its place (#1667). Slots that aren't add-ons leave the groups alone in which an add-on
  slot is selected and they have no articulation of their own; in the others they write their own direction (#1669).
  Without latch its key isn't one that comes before a held key's release. Each group's triggers are listed once, by
  position, so that the work grows with the triggers, not their square (#1669). Played into the track, it sends its on
  events on the channel the notes play on (the selected slot's), and without latch its off events where the key is
  released, on the channel its on events went to, and leaves the selected slot as it is; its trigger, and that of a slot
  that isn't an add-on with an articulation of its groups, sends the off events of an add-on slot of its groups that is
  on, also with latch (#1667). An add-on slot that is on follows the notes to another channel: where another slot with a
  channel of its own is selected, the default slot comes back on another, the MIDI track is set to another channel (back
  to Any: the selected slot's channel, its trigger's, or with none selected the default slot's own or the channel of the
  add-on's trigger), or its key is pressed again on another channel, its off events go to the channel its on events went
  to and its on events to the new one (#1718). Unlike playback, the input keeps one selected slot and its add-ons on one
  channel: on a track without a MIDI channel, notes played on another channel than the selected slot's get no output
  events on theirs (#1744). Without latch, the default slot coming back where a key is released ends no add-on slot: one
  whose key is still held keeps its groups, in the track and in a recording, where the default slot's directions leave
  those groups alone, also where it has an articulation of them (#1718).
- **Remote triggers** (pp. 1263, 1268, 1282). In what a recording brings to a track with a map (`recording.add`), the
  notes whose pitch is a slot's trigger (Key Switch), or the program changes whose program is one (Program Change),
  aren't recorded; they select their slot instead: a direction for each group that has directions, the slot's own or
  a reset, where they come, and the slot's attributes on the notes that start while it is selected. Without latch
  the default slot comes back where the key is released.
- **Remote triggers on the MIDI input** (pp. 1263, 1268; `MidiSequencer::triggerSlot`, on the audio thread). On a
  track with a map, a trigger key or program played into the track (its MIDI input, `midi.inject`) doesn't reach the
  instrument: it selects its slot, which sends the off events of the slot before and its own on events (a key switch
  as a note-on and its note-off), on the slot's channel, else the MIDI track's channel, else the trigger's. The notes
  played after it get the slot's channel, transpose and velocity before the track's MIDI modifiers; the default
  slot's until a trigger comes, and again once another map is assigned or what the map's slots play from the input
  changes: their triggers, output mappings, channels, transpose and velocity, not their names, colors, articulations
  or length. A trigger key's note-off still ends the note its note-on played before the key became a trigger (a map
  assigned, or the key made a trigger, while it was held). Without latch the default slot comes back where the key is
  released, on the same channel. A MIDI track set to another channel (`channel.set` `midiChannel`) sends the selected
  slot's off events on the channel its on events went to and its on events on the new one, unless the slot has a channel
  of its own, so the instrument there has them before the next note. What is recorded keeps the triggers for
  `recording.add`, which turns them into directions and attributes.
- **Articulation map files** are JSON: the map as `articulationMap.set` takes it, with `"format":
  "gnubase.articulationMap"`. Track presets and track import bring a track's map along, or use the project's map
  that is the same (`src/engine/document/trackpresets.cpp`).

## In the UI

- **Articulation Map Setup** (MIDI > Articulation Map Setup..., the UI command `midi.articulationMapSetup`, and the
  inspector's Setup... button; `resources/ui/articulation-maps.rml`, pp. 1264-1283). The project's maps on the left: Add
  Map, Duplicate Map, Remove Map, Import Map and Export Map (the OS's file dialogs through
  `gnubase.ui.importArticulationMap` and `gnubase.ui.exportArticulationMap`; Export Map offers the map's name as the
  file name, with the characters file names can't have replaced, `engine::safeFileName`, and saves a file for each map
  the list selects, one file dialog after the other), and Assign to Track for the selected MIDI or instrument track. Add
  Map asks for the new map's name in its dialog (p. 1267, `resources/ui/articulation-add-map.rml`), which adds it on OK
  and says what is missing when the name is empty; with a track, Import Key Switches beside Add Map, checked, makes it
  import the track's key switches too (p. 1285). On the right the selected map: its name, Remote Trigger (Key Switch or
  Program Change) and latch; its groups; its articulations with their type, group, display, the text they show or a
  drop-down of the symbols, and category (pp. 1269, 1277); its sound slots with their articulations (names separated by
  commas, and what an articulation shows drawn beside them where it shows a symbol) and remote trigger; the output
  mapping (status note, controller, program or
  attribute; data 1 and data 2; on or off events, which an attribute output doesn't show, its Data 1 being its type
  16-31 and its Data 2 its 16-bit data, and switching status keeps both in range) and MIDI modifiers (channel 1-16 or
  empty for the notes' own, length and velocity in percent, transpose) of the slot picked with its radio button, which
  an add-on slot doesn't have (`.add-on-modifiers` says so instead). Each change goes to `articulationMap.set` at once,
  text fields with Enter or when they lose the focus; a change the engine refuses shows its message and the field as it
  was, and so does an import or export that fails. While it is open it follows `articulationMap.added`, `changed` and
  `removed` and `project.reset`, so it shows the maps after an import, an undo or a change through MCP or Lua, and
  selects a map that comes; it unsubscribes its handlers when it closes (`gnubase.off`), as the profile manager and the
  workspaces organizer do. Like them it opens once (`AppUi::openOnce`): opening it again, from another window's
  inspector or the UI command through MCP, brings the open one to the front, so that one set of handlers follows the
  engine. Opened again for another track, it is that track's setup: it selects the track's map, if it has one, and
  Assign to Track assigns to it (the setup's `track` attribute and its `trackchange` event). Opened again without a MIDI
  or instrument track selected, it has no track, as when it opens without one, and hides Assign to Track. Opened again
  for the same track, it keeps the map it shows. A new or loaded project (`project.reset`) drops its track too, since
  object ids are per project: Assign to Track would otherwise assign to whatever track has that id in the new project.
  The maps list has a search field (by name) and Show only Maps used in this Project, and marks the maps the project's
  tracks use with P (p. 1267), which follow `track.added`, `track.changed` and `track.removed` and Assign to Track
  (#1667). Where they leave the selected map out, the first map listed is selected, or none with none listed. A
  Ctrl-click (Cmd) adds a map to the list's selection and a Shift-click selects the maps between them: the Remote
  Trigger Mode and the Latch Mode then change all the selected maps at once (`articulationMap.setTriggerMode`, one undo
  step), while the rest of the setup shows the map clicked, also when a second Shift-click makes the range smaller (p.
  1268). Remove Map removes the maps the list selects, in one undo step (one `articulationMap.remove`, or a
  `history.transaction` of them for several). The list's selection is kept by the maps' ids, as the map shown is, so
  that a map another client or an undo removes leaves the same maps selected, where a place in the list means another
  map. The sound slots have Add Sound Slot, Add Sound Slot (Add-on), Duplicate, Move Up, Move Down and Remove Sound Slot
  beside their list, where the manual lists them (pp. 1269-1270, #3381), and the Sound Slot Actions button of the menu
  beside those. The menu (p. 1272, #1113) has all of them and the actions that the manual leaves to it, and acts on the
  slot picked with its radio button: Add and Add (Add-on) (marked Add-on in its row) add a slot with the articulations
  checked in the articulation combinations, named after them; Duplicate (without the trigger), Move Up, Move Down, As
  Default, Cut, Copy, Paste (after the picked slot) and Delete send the slots to `articulationMap.set`, and pick the
  slot they move or add once the engine took the change (an add-on slot isn't the default: it stays picked); Copy and
  Cut keep a copy of the slot, down to its output mapping, which later changes of the slot leave as it was (#1667).
  Rename asks for the picked slot's name in its own dialog (p. 1273, `resources/ui/articulation-slot-name.rml`), and
  Reset Color takes its color away, which is the default one; Color opens the pane that picks it (p. 1269,
  `resources/ui/articulation-slot-color.rml`), whose OK gives the picked slot the color it shows and whose Cancel keeps
  the slot's own, also none. Below Rename the Remote Trigger submenu (p. 1273) has Transpose Up and Down, which change
  the picked slot's trigger by a semitone, and Transpose All and Reassign All, which open dialogs of their own (p.
  1274): `resources/ui/articulation-transpose-all.rml` takes how far the triggers move, in semitones or octaves, up or
  down, and whether all maps of the project move, and `resources/ui/articulation-reassign-all.rml` the Start Key and the
  Key Mapping (all, white or black keys) or, for a map that triggers by program changes, the Start Program Change, with
  Skip First Slot. OK runs `articulationMap.remoteTriggers`, and Rename `articulationMap.set`, through the setup for the
  id of the map the dialog was opened for, not for the map the setup shows then, since it selects a map that another
  client adds meanwhile; the setup shows the slots as they are then, and a refusal shows in the dialog, which stays
  open, as does a map or a slot that is gone (pp. 1273-1274). Remove All runs `articulationMap.remoteTriggers` without a
  dialog. Show Keyboard Preview (Key Switches only), a toggle, shows the keyboard preview (pp. 1270, 1273): the keys the
  shown map's sound slots trigger, white and black in a row from the octave of its lowest trigger to that of its
  highest, the keys a slot triggers marked in the highlight color of a key and naming it in their tooltip
  (`.chord-pads-key.remote`, the shared keyboard classes of the chord pads, which the themes color), and none for a map
  whose slots program changes trigger.
  While the setup waits for a key from the MIDI keyboard, the keys are highlighted (`.chord-pads-key.hover`). A click
  into a slot's Remote Trigger field assigns its trigger from the MIDI keyboard (pp. 1269, 1271): the setup listens to
  the MIDI inputs (`midi.activityListen`) until the next key switch, or program change for a map that triggers by those,
  comes, says which key it waits for in its message, and gives it to that slot (`articulationMap.set`), which reads the
  map's remote trigger mode as the engine has it, not as the rows wait to show it. A change that
  comes while the field waits, or while a handler of the setup's elements runs, writes the rows in the next step of the
  shell (`gnubase.later`), once the event is over: the field keeps its focus and keeps listening, and RmlUi's focus
  change never holds a row that the setup took away ([ui-lua.md](ui-lua.md)). Every function of the setup's Lua is
  wrapped for that, the ones its elements call directly, such as the search field's `show`, and the ones the small
  dialogs call, such as `setSlotName`, so a change that comes in one of them is written after it. A change that waits
  is written too when the handler's own command changed the map first, and a track's change among those that wait
  writes the maps' P marks again, which a change of a map alone may leave as they are. The articulation
  combinations (pp. 1275-1276) list a check box for each articulation of the map by group, the picked slot's checked,
  written again when a group or an articulation changes or the picked slot's articulations are typed (#1667), sorted by
  category under a heading for each (`.combination-category`, the articulations of no category first, under No Category
  unless the group has no other heading),
  each showing what its articulation shows instead of its name; a click on a heading collapses its articulations
  (`.combinations`, which then has the state class `hidden`) and shows the expand icon in place of the collapse icon,
  and the buttons Expand All and Collapse All do so for every category of every group (p. 1276). What the user checks
  stays checked while the map changes, so that Add Articulation of the pane keeps what was chosen for a slot that is
  still missing it (p. 1281). The names checked belong to the map the setup shows and to its picked slot, so that
  another map, or another slot, has its own articulations checked; a slot that moves, one that comes between the slots,
  and one that leaves drop them for the map, since the slots that come to those places show their own. Apply to Slot
  gives the picked slot the checked ones, and the search shows only the articulations whose names have one of its terms,
  separated by `OR` or `|`, with the headings of the categories it leaves without articulations hidden (the state class
  `searched-out`). Add Custom Articulation shows the pane below them (pp. 1276-1278, `#custom-articulation`): the name
  of the new articulation (none: the setup says `articulationMaps.articulationNameRequired`), its display and the text
  or symbol it shows, its type, and under Advanced its category, its playback technique (which the pane offers the
  common techniques the engine ships and the ones the project's articulations have for, each with its readable name: an
  articulation without a technique of its own has its name as one, p. 1277), its alias (one of the map's articulations)
  and its fallback (a playback technique, p. 1278), which Add
  Articulation sends with `articulationMap.set`; the articulation goes to the end of the map's articulations, in the
  first group, since the pane has no group, the pane hides and its fields are empty again. The MIDI modifiers have
  Attack Compensation, Separation and the pitch and velocity ranges too.
- **Inspector** ([inspector.md](inspector.md), p. 1263): MIDI and instrument tracks' Articulation Map section chooses
  the track's map, or No Map (`track.set articulationMap`), and opens the setup.
- **Articulations lane** (`ui::ControllerLanes`, pp. 1287-1289): the lane type `articulations` of the key, drum and
  in-place editors' controller lanes (`editor.set lanes`, the Create Controller Lane menu's Articulations). The map is
  the active part's track's, else the first shown part's track's; the lane shows and edits only the parts whose track
  has that map (#1498). Its first row is the sound slots lane: each note's slot (`.sound-slot[part][note]`, its name as
  text and title) from its start to its end, as `midi::soundSlots` chooses it from the map and the part as `project.get`
  lists them (`articulationMap.soundSlots` gives MCP and Lua clients the same), in the slot's color where it has one
  (the only color code sets there, user data like the track colors), with the state class `.light` or `.dark` for a
  light or dark slot color, on which the themes write the slot's name in a dark or a light color. The lane keeps its
  elements while their RML is the same, so code also takes away a width an element no longer has; a slot that loses its
  color loses its class `.light` or `.dark` with it, so its elements are new and have none. A row per articulation of
  the map follows (`.articulation-row[articulation-row]`, its name beside it in the lane's header): directions
  (`.articulation-item.direction[part][controller]`) last until the next direction of their group or the part's end, a
  reset (`.reset`) is as wide as the style makes it (p. 1290); attributes (`.articulation-item.attribute[part][note]`)
  are on their notes, as long as them. Directions and attributes whose names aren't the map's don't show (p. 1291).
  Muted ones have the state class `.muted`, which the themes show in gray (#1684, p. 1289), also selected or outside
  the part editing mode (#1799); a muted direction ends no direction before it, which lasts on through it as it plays,
  while it keeps its own span (#1762, #1799). The key editor's mute tool mutes the direction or attribute clicked
  (`controller.set` `muted`, `note.set` `mutedArticulations`), or unmutes it, one undo step each; the drum editor's
  toolbar has it too. With the draw tool a click in a direction's row adds it on the quantize grid (Ctrl: off it) to the
  part there (`controller.add`), but not where the row's direction already starts, in an attribute's row to the notes
  that sound there and started last, in place of their attribute of the same group (`note.set`); a click on a direction
  or attribute removes it, as the erase tool's does. The lane menu's Select All Events on Lane selects the lane's
  directions.
- **Groups and the sound slots lane** (#1580, pp. 1287-1288; the view's `collapsedGroups` and `soundSlotsLane`,
  `editor.set`). A collapsed group is one row (`.articulation-row.collapsed[articulation-group]`) where its first
  articulation's row would be, the group's name beside it (`.articulation-name.collapsed`), with the directions and
  attributes of all its articulations, each with its name. A click on an articulation's name collapses its group, on a
  collapsed group's name expands it. Collapse All Groups, Expand All Groups and Show/Hide Sound Slots Lane are buttons
  on the lane, under the articulations' names (`.articulation-control[lane-action]`, pp. 1287-1288, #1658). Hidden, the
  sound slots lane's row stays empty beside the lane's name, so the articulations' names stay beside their rows. The
  draw tool adds nothing in a collapsed row, which has no articulation of its own; it and the erase tool remove the
  directions and attributes there.
- **Selecting and deleting** (#1580, pp. 1289-1290). With the object selection tool a click selects the direction
  (`controllerSelection`) or the attribute pressed with its note (`selection`, the entry's `articulations` naming the
  attributes selected of it, #1688), and nothing else; Shift or Ctrl (Cmd) adds or removes it, a click beside them
  deselects. A note stays selected while one of its attributes is; a note selected elsewhere, an entry without
  `articulations`, has all its attributes selected (#1658), and Shift on one of them removes it from them, so that the
  note stays selected with the others (#1688). As the attribute selection is the editor view's, `editor.get` shows it,
  Lua and MCP select single attributes with `editor.set` (only the note's own, not none, #1762), and a new selection of
  the note elsewhere selects all its attributes again; the notes that stay selected as the note display's selection
  changes, as with Shift and a click on another note, keep theirs (#1762). An attribute that goes leaves the entry, and
  a note whose attributes selected all went, as after Delete, is no longer selected. A press on the lane gives it the
  keyboard focus (on the lanes' root, as the lane's elements can go with the next render), which its state class
  `.focused` shows, a frame the themes draw over the whole lane (`.controller-lane-frame`, taking no room, so that the
  area lines up with the other lanes'), as around the docking zone with the focus (p. 100, #1658, #1688), while the
  root has the focus, also when a menu gave it back: Delete, Backspace or Edit > Delete then removes its selected directions and attributes
  (`controller.remove`, `note.set`, one undo step), not the notes, as the reference does (p. 1289). With the object
  selection tool an arrow in a direction's upper left corner (`.articulation-menu-arrow`, shown while the mouse is over
  the direction or it is selected; beside a reset, which is narrower than it, so that a press on the reset selects it,
  #1688) opens its event pop-up menu (`#controller-articulation-menu`, p. 1290, #1658), as a right click on it does;
  Reset, checked on a reset, makes it a reset or a direction again (`controller.set` `reset`). A direction of a part
  that isn't editable has neither.
- **Articulations field** (p. 1290): the key and drum editors' info line shows the first selected note's attributes,
  names separated by commas; typed, they replace every selected note's, and typed empty, they go. A warning sign
  (`svg.icon.warning`, which the themes color for every warning sign, the field's state class `.unknown`) shows where
  one of them isn't an attribute of the note's track's map (#1580, p. 1291), as `ui::unknownArticulations` finds. The
  button beside the field (`button.articulation-menu`) opens its pop-up menu of the map's attributes
  (`#key-articulations-menu`, the first selected note's checked, p. 1290; the project window's info line has the field
  for an in-place editor's notes too, with the menu `#info-line-articulations-menu`, which the info line makes in its
  own document and takes away with it, as the key editor does, so that a floating info line has one as well,
  [inspector.md](inspector.md)): one
  chosen goes to every selected note of a track with the first selected note's map in place of its group's attribute,
  or, if the first selected note has it, goes from them (`ui::toggleAttribute`); the notes of tracks with another map or
  none keep theirs (#1658). The info line and the list editor join and split the names with `ui::joinNames` and
  `ui::splitNames` (`ui/articulationnames.h`).
- **List editor** (p. 1291, [list-editor.md](list-editor.md)): directions are events of the type Articulation with the
  direction's name in the Attributes column, without a channel; a note's Attributes column has its attributes. Both can
  be typed there. A warning sign follows the column where a direction or one of a note's attributes isn't the track's
  map's (#1580, p. 1291). A click on the column opens its pop-up menu (`#list-articulations-menu`) under it, a right
  click at the mouse (#1658); a click on another row's cell opens it for that row, a second click on the same cell
  closes it, also after the rows rendered anew meanwhile (#1799), and a cell whose text is edited (`.editing`) doesn't
  open it (#1688): for a note the map's attributes, one chosen toggling on the note in place of its group's, for a
  direction the map's directions, one chosen renaming it. Its checked items stay checked while the list editor
  renders.
- **Empty lists from Lua.** Lua has no empty list apart from an empty table, which becomes a JSON object: where a
  command's parameters take a list, the Lua functions make it an empty list (`src/scripting/runtime.cpp`), so that the
  setup can take the last articulation of a slot away.

## Our decisions

- **A sound slot's Length doesn't shorten a note played in** (p. 1271): it is a percentage of a length that isn't known
  while the key is held, and holding the note-off back would make the instrument feel wrong to play. A live note ends
  when its key does, and a recording keeps the length it was played; playing the note back applies the slot's Length
  once, as to every other note of the slot. Velocity, channel and transpose apply to live notes as they do in playback.
- **A sound slot's color shows in its row** (p. 1269): the sound slots list starts each row with a swatch of the slot's
  color, which a click picks that slot and opens the pane that changes the color, and a slot without a color of its own
  has no swatch. OK in that pane without a color picked only closes it, so that the slot keeps the color it had, also
  none, and no undo step is made for it.
- **The order a slot is looked up in, and a note's technique that outlives its map** (pp. 1277-1278): the manual names
  the alias and the fallback but not the order the sound slots are tried in, nor what a note keeps of an articulation
  when another map plays it. Both are described under "In the engine" above.

## Not yet

Importing the reference's own files and other applications' maps. MIDI 2.0 input attributes on Windows need the Windows
MIDI Services backend switched on ([windows-midi-services.md](windows-midi-services.md)).

## Checks

- `tests/articulationmaps_ui_tests.cpp` drives the app with `ui::Automation`: the inspector's section opens the setup,
  which adds a map in the Add Map dialog, renames it, adds an articulation and a slot with it, a remote trigger, an
  output mapping and a transpose, shows a refused change's message, assigns the map to the track; the inspector takes it
  off again, and the MIDI menu's setup removes it. Its attribute output test switches a mapping to Attribute, types its
  type and data, sees a refused type, finds Event Mode hidden and switches back to Note. Its second test case shows
  changes from elsewhere (an add, a rename, an undo), exports and imports a map, which the setup selects, shows why an
  import and an export failed, and offers a map's name with a slash as a file name without it. Its third test case opens
  the setup, the profile manager and the workspaces organizer twice each and counts their Lua handlers (`gnubase.on`):
  one set while open, none after. Its fourth test case opens the setup for one track, another and the first again, and
  assigns the map it selected to the last. Its fifth opens it again for the same track, which keeps the map browsed to,
  then without a track, which hides Assign to Track, then for the track again. Its sixth opens it fresh without a track,
  which hides Assign to Track, then for the track and starts a new project, which drops the track, then for a track of
  the new project. Its seventh to tenth test cases check the Articulations lane: the sound slots each note plays in
  their color, a direction and an attribute drawn and removed with the draw and erase tools; a reset's own width, and
  the lane in the drum editor; the key editor's Articulations field setting and clearing the selected notes' attributes;
  the list editor's Articulation events without a channel, a direction renamed and notes' attributes typed and cleared.
  Its eleventh to fourteenth (#1498): a slot color's light or dark class, a cleared color and a width a kept element no
  longer has, and the articulations' names beside their rows; no second direction where the row's starts, and Select All
  Events on Lane selecting the directions; only the parts whose track has the lane's map shown and edited; the lane in
  the in-place editor. Its test case for #1113 checks the maps list's P mark, Show only Maps used in this Project and
  search, an add-on slot added from the Sound Slot Actions menu's Add (Add-on) after a checked combination, the
  combinations' search with OR, Attack Compensation and the maximum velocity typed, Move Up and Down, Copy, Paste and
  Cut, Transpose Up, and Reassign All, Transpose All and Remove All in the Remote Trigger submenu, the first two in
  their dialogs. The one after it (#1667): the P marks after `track.set` and Assign to Track, a search that leaves the
  selected map out, the combinations after an articulation's rename and a slot's articulations typed, Apply to Slot, As
  Default refused for an add-on slot, Duplicate, As Default, the clipboard after an output mapping is added, Transpose
  Down, Reassign All on white keys with Skip First Slot in its dialog and Transpose All by an octave of all maps there.
  One (#3381, p. 1281) keeps the combinations' checks with the map and the slot they were made in: a check for one
  map's slot, another map's own slot showing its articulations checked when the list shows it, and Apply to Slot
  giving each map's slot the articulations it shows; another (#3381) drops them where the slots move, so that a slot
  that Remove Sound Slot, Move Up or Down, Duplicate or Paste brings to a place shows its own articulations.
  One more (#3381, p. 1269) gives the picked slot the color picked in its pane, which opens on the slot's own, Cancel
  keeping it and Reset Color taking it away, in one undo step; another checks the swatch each row starts with: the two
  slots' colors shown, a click on the second one's swatch opening the pane on that slot's color and picking the slot,
  whose OK gives it the color picked, Reset Color leaving it without a swatch, and OK without a color picked only
  closing the pane, without an undo step.
  A test of its own (#3381, pp. 1267, 1269, 1271, 1273-1274) adds a map in the Add Map dialog and checks its name,
  resets a slot's color and renames the slot in their dialogs, which keeps a name that is only spaces and says what is
  missing, and assigns a trigger from the MIDI keyboard: a note-on of a dummy loopback input becomes the picked slot's
  trigger of a map that triggers by key switches, a program change that of a map that triggers by those, and a note-off,
  or a key for such a map, sets nothing, and the map's name that came while the field listened showing once it goes.
  Two more (#3381, pp. 1268, 1270, 1273): a Ctrl-click adding a map to the list's
  selection and the Remote Trigger Mode and the Latch Mode changing both maps in one undo step each, which an undo takes
  back, and a plain click then changing one; Show Keyboard Preview showing the keys the slots trigger from the octave of
  the lowest to that of the highest, the used ones marked and naming their slots, following a typed trigger, the keys
  highlighted while a trigger field takes one and not after a click elsewhere, hidden again with the action off and for
  a map whose slots program changes trigger. Two more (#3381, pp. 1267-1268, 1270): a Shift-click on the fourth of four
  maps showing that map, also after a click that changes nothing, on the map selected already, with Shift+Down showing
  the map that came; B removed through the engine API while A and C are selected and A shown, which keeps A and C
  selected and A shown, the Latch Mode then changing A and C and not D; the Remote Trigger Mode of the selected maps
  hiding the keyboard preview of the map shown, an undo showing it again; Remove Map of two maps selecting the one left
  after one undo step, and Export Map asking for a file for each of them, named after the map. Two more (#3381, pp.
  1269, 1276-1277): an articulation that shows text or a symbol, the text field and the drop-down of the symbols the
  display switches between, the symbol drawn beside the name in the articulations list and in the sound slots, and one
  chosen for another articulation coming to the map and to the list; the combinations sorted by category under a heading
  for each, Collapse All hiding every category's articulations and Expand All showing them again, a click on a heading
  collapsing its own, and the search hiding the headings of the categories it leaves without articulations. Its last one
  (#3381, pp. 1276-1278) checks Add Custom Articulation: the pane its button shows and hides, what it says when the name
  is empty, and the articulation it adds with the name, the type Attribute, the category and the symbol typed, which the
  combinations then list under its category. One more (#3381, pp. 1277-1278) gives the pane's Advanced section the
  playback technique to type or to choose from the common ones the engine ships and the ones the project has, each with
  its readable name, the alias to choose among the map's articulations and the fallback to choose among the techniques,
  and checks the articulation it adds with all three. One
  of them (#3381, pp. 1269, 1276) gives two of three articulations a symbol and checks that the Articulations lane's
  labels draw it where there is one and keep the name as the tooltip, and that the key editor's Articulations menu of
  the notes draws the attribute's symbol with its name as the tooltip. The ones after it (#1580):
  groups collapsed and expanded with the lane's
  buttons, which the other lanes don't have, and their names, an attribute erased in a collapsed row, the sound slots
  lane hidden and shown; directions and attributes' notes selected with the object selection tool and Shift, Delete and
  Backspace removing the selected directions and attributes but not the notes, and Reset from a direction's pop-up menu,
  from its arrow and a right click, checked on a reset, and no arrows for the other tools; the warning sign in the info
  line and the list editor; the info line's and the list editor's pop-up menus, the list editor's opening on a click and
  keeping its checks while it renders. Two more (#1658): an attribute deleted while the note's other one stays, Shift
  adding and removing an attribute of a selected note, all attributes of a note selected elsewhere, and the lane's
  `.focused` while it has the keyboard focus; the info line's pop-up menu changing only the selected notes of tracks
  with the first one's map, also of a track with another map. The last ones (#1684, #1688): the mute tool muting and
  unmuting a direction and an attribute, `.muted`, and the slots the notes play then; the attribute selection in
  `editor.get` and `editor.set`, a new selection of the note selecting all its attributes, Shift removing one of all,
  Delete with the lane's frame; a press on a reset selecting it and its arrow beside it; the list editor's menu opening
  for another row's cell and not while a cell is edited, and closing on a second click on its cell after the rows
  rendered anew (#1799); a direction lasting on the lane through a muted one, which keeps its own span, and the note
  display's selection changes keeping the lane's attributes selected of the notes that stay (#1762). One more (#1114):
  Add Map with Import Key Switches checked imports the test synth's key switches, unchecked it adds an empty map;
  without a track the option is hidden. `tests/scripting_tests.cpp` checks empty Lua tables as lists and `gnubase.off`.
- `tests/articulationmaps_tests.cpp`: maps added, copied, changed and removed with their errors and undo, a track's map;
  directions and attributes; playback through the slots' output events and MIDI modifiers, the closest slot and resets;
  a custom articulation's playback technique, alias and fallback, of which an alias must name another articulation of the
  map and a fallback is a technique (#3381, pp. 1277-1278); the order a slot is looked up in, with the articulation
  itself before its alias, before an articulation of its technique and before its fallback's, and a loop of aliases
  ending; a note that keeps its articulation's technique when a map that names it differently plays it, saved after the
  map that knew its name was removed; and a live note that the slot's Length doesn't shorten, ending where its key does,
  which the recorded note keeps while playback applies the slot's Length once (#3381, p. 1271);
  export and import round trip with errors; maps, the tracks' maps and articulations saved and loaded; remote triggers
  in recordings, key switches with and without latch and program changes; renamed and removed articulations in the
  parts, shared copies on other tracks and other track versions; a key switch at the project's start before a lower
  note; key switches at one sample in the order the track sends them, from two parts over each other (#1521); the sends
  before the modifiers getting the key switches; no output events for notes that don't play (their probability, a muted
  drum sound); a slot's off and on events where it differs from the last one the track sent, across parts; Merge MIDI in
  Loop with the directions in effect, the directions in every new part where it makes several, keeping the key switches
  of three parts, the middle one with a part of its own, and over several parts onto a new track with the map, with
  resets only where a direction of their group is in effect, on one track and in the lane two tracks share (a reset
  where the second track's part starts while the first's direction is in effect, none once that direction was reset);
  muted directions and attributes selecting no slot, refused on attributes the note doesn't have, and going with their
  attribute; saved and loaded, renamed with the map and not in effect in Merge MIDI in Loop (#1684); the selection's
  `articulations` (#1688), `editor.set` refusing attributes the note doesn't have and an empty list, and a note leaving
  the selection once its selected attributes are gone (#1762); a loaded project's mutes, only the note's own, each once,
  and Merge MIDI in Loop copying a muted direction inside the range, muted (#1762, #1799); the slots a map and a part as
  `project.get` lists them choose (the sound slots lane's) and `articulationMap.soundSlots`, and the `articulations`
  lane type, which `controller.line` refuses; track presets and track import with the map; remote triggers played into a
  track (`midi.inject`, `midi.capture`), the default slot after another map or other slots but not after a slot's new
  name or color, and a held key's note-off once it is a trigger. `tests/midipatches_tests.cpp` plays them into a MIDI
  track set to a channel: key switches with latch, the selected slot going out again when the track's channel changes,
  the default slot coming back on the track's channel where a trigger key is released without latch, program change
  triggers, and an add-on slot following the track to another channel, back to Any and to a slot's own channel (#1718).
  Its last test cases (#1113): add-on slots' output events besides the slot of the other groups, and the default slot
  refused as one; Attack Compensation, Separation and the pitch and velocity ranges, with a range refused; slots
  changing in the order the notes play with Attack Compensation; `articulationMap.remoteTriggers` transposing one map
  and all with one undo step, refusing triggers out of range and `semitones` past -127 to 127, reassigning on white and
  black keys with Skip First Slot, which doesn't give the first slot's trigger again, and past 127, program changes, and
  removing them; `articulationMap.setTriggerMode` changing the remote trigger mode and the latch of several maps in one
  undo step each, refusing a map that is gone without changing the others, and what it needs (maps and one of the two
  settings) (#3381); Separation for the controller and program changes and after the start of the note before; add-on
  slots on the notes' channel and following them to another; an add-on slot's trigger played into a track
  (`midi.inject`); remote triggers in a recording also check one recorded with latch before another slot's trigger and
  without latch while another slot's key is held, with its attribute on the notes, a slot with an articulation of their
  groups taking their place, a second add-on slot of their group replacing them, add-on slots triggered by program
  changes, and the default slot coming back without latch leaving the groups of an add-on slot whose key is still held
  alone; add-on slots played into a track with latch, ended by another of their group and by a slot with an articulation
  of it, on the selected slot's channel, pressed again on another channel, following the notes to the default slot's
  channel where it comes back, and pressed again after a setup edit put another one on into its group (#1744); a slot
  following the notes to their own channels in playback, as its add-ons do (#1718), and a chord across two channels
  keeping both channels' slots, and notes of two own channels whose slots share a channel of their own, alternating
  slots, sending their slot and add-on there again each time (#1744). Import Key Switches (#1114): those of a test
  instrument in the test process and through a plugin host process, before and after it loads another preset, also for a
  MIDI track playing it (#1988); the directions and slots of the built-in test synth's key switches, one undo step, a
  MIDI track's instrument, the settings given changing the imported map, and the refusals (an instrument without key
  switches, no track, a MIDI track that plays none). `tests/vst3_adapter_tests.cpp` checks the key switches that the
  `KeySwitches` extension gives for the adapter test plugin's `IKeyswitchController`, which follow the program it loaded
  and leave out a key outside 0-127, in the test process and through a plugin host process after a program change, and
  no extension for a plugin without one (#1988). `tests/midi_tests.cpp` and `tests/sequencing_tests.cpp` check the
  chased key switches, and `tests/sequencing_tests.cpp` a jump with the chase limited to parts into a part that
  continues the slot of the part before it (#1521), and a MIDI track heard again there after it was disabled (#1600);
  `tests/midi_tests.cpp` the sound slots' chase index with the chase limited to parts: between parts and after them, a
  part's later event of the slot's kind and the slot's at one position, and a slot's event at the position, playing and
  stopped (#1600); `tests/rtcheck_tests.cpp` plays remote triggers through the RT checker.
- `tests/articulationnames_tests.cpp` (`[unit]`): names joined and split at commas, a track's map and the names it
  doesn't have, the pop-up menus' items and an attribute toggled in place of its group's (`ui/articulationnames.h`).
- `tests/articulationmaps_tests.cpp` also checks the MIDI 2.0 attribute output: its validation and refusal of bad
  types, data, off events and second attribute outputs, its saving and loading with old maps unchanged, a note reaching
  a test instrument plugin with its slot's attribute while MIDI 1.0 captures the key switch, incoming `midi.inject`
  attribute validation, recorded attributes selecting the map's slot and setting the note's articulations, live
  monitoring selecting the slot whose attribute a note-on carries, and a MIDI 2.0 input port's note-on attribute
  recorded into the map's slot. `tests/clap_adapter_tests.cpp` checks the CLAP adapter sends a note's attribute as a
  MIDI 2.0 note-on packet, and `tests/vst3_adapter_tests.cpp` checks the VST3 adapter sends it as VST3's integer note
  expression.
