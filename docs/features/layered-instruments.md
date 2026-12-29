# Layered instruments

A layered instrument (#1854) plays several instruments, samplers and drum machines from one MIDI track. It is not in
the reference manual; it follows the layer idea of the other workstations and the folder of instrument tracks, with the
difference that the MIDI lives once, on one track.

## In the engine

A layered instrument is made of tracks that already exist in the project, so the mixer, routing, automation, freezing
and undo work on them as they always did:

- a **folder track with a group channel** (the layered instrument's channel, which names it in the commands: its track
  id is `folder`). It sums the layers, so the mixer shows the layers' channels under it, folded like a group;
- the **source**, a MIDI track (a new one is made in the folder; an existing `source` stays where it is), which holds
  the parts and controllers that every layer plays;
- the **layers**, instrument tracks in the folder (a plugin, the sampler, the drum machine, any instrument), in order.
  Each plays through the group channel. A layer's level, pan, mute and solo are its channel's (`channel.set`); a layer
  track's own parts play on it too, as on any instrument track.

Each layer has a **filter** on what it receives from the source: `keyLow` to `keyHigh` (0 to 127), `velocityLow` to
`velocityHigh` (MIDI 1.0 velocities, 1 to 127), the MIDI `channels` (1 to 16) and a `transpose` in semitones, which is
added to a note that passes and plays nothing beyond 0 to 127. The key and the velocity are those of the note as the
source plays it: after the source's MIDI modifiers (transposition, velocity shift and compression, ranges, random), its
drum map, its sound slots, the chord track, the part's velocity and transposition and the transpose track, and on the
MIDI channel the source plays on (a fixed one of the source track, or the note's own). The modifiers of the layer's own
channel then apply to the notes that pass, after the layer's `transpose`: they never change what its filter sees.
Controllers pass by their MIDI channel (poly pressure follows its note, or the key it names plus the transposition);
SysEx and program changes without a channel pass. A pedal's release (sustain, sostenuto and soft pedal below 64) passes
on every channel, so that a pedal that went down while its channel passed is let up when the filter changes.

| Command | What it does |
|---|---|
| `layered.create` | A folder with a group channel, the source (an existing MIDI track as `source`, or a new one in the folder) and existing instrument tracks as `layers`, which move into the folder |
| `layered.list` | The layered instruments: `folder`, `source` and the `layers` with track, channel and filter |
| `layered.addLayer` | A new layer: an existing instrument `track`, which moves into the folder, or a new track playing `instrument`; at `index`, with the filter's parameters |
| `layered.removeLayer` | Removes a layer with its track, or with `keepTrack` the layer alone |
| `layered.moveLayer` | Reorders the layers; they sum in that order, and the layer's track moves in the folder to match (so does `layered.addLayer` with `index`), so that the track list and the mixer show the same order |
| `layered.replaceLayer` | Changes the layer's instrument (`channel.set` `instrument`), keeping its filter, level, pan and place |
| `layered.setLayer` | Changes the filter |
| `layered.split` | Back to separate instrument tracks: each layer's track gets copies of the source's parts (a pattern event's as a plain part with the notes of its pattern) with the notes and controllers its filter lets through as the source plays them, the notes transposed, and the source's delay ([playback.md](playback.md)) added to its own, and the source's inserts, articulation map and automation lanes ([below](#splitting)); the source goes, the folder stays. `leftOut` lists what didn't fit |

Each is one undo step and emits `layered.changed` with the whole list (also on undo and redo, and when `track.remove`
takes a layer away; removing the source or the folder takes the layered instrument away). `project.get` has the list as
`layered`. `track.removeEmpty` keeps the tracks of a layered instrument: layers have no parts of their own.

### How it plays

The render snapshot compiles the source's parts once for every layer, into the layer's channel, through its filter: a
note is decided by its start, with its length and its note-off. The layer that gets a note plays it from its note-on to
its note-off whatever the filter does meanwhile, so no note hangs: a note that sounds when the filter changes ends at its own end, as
any note does. The same goes for a pedal, whose release passes every channel filter. Every layer gets a
note at the sample the source's note has, as it has in the source, and layers run in parallel and sum in the group
channel in layer order, so renders stay bit-identical for any number of processing threads.

The source's **MIDI inserts** below the divider, which play its parts, can't be compiled. With any that is on, or with a
mute lane on the source, the layer gets the source's parts, modifiers and inserts as a channel of their own
(`RenderChannel::layerFeed`), and its sequencer runs one more sequencer that plays it (`MidiSequence::feeder`), for this
layer alone, so that its own delay applies too. What the inserts play, at their samples, passes the filter and then the
modifiers of the layer's own channel as it comes (`MidiSequencer::takeFeed`), whose random position and length don't
apply there. The layer remembers where each note went, as for live input, which then goes through the same inserts. When
such an insert comes or goes, the notes that it played end. The feeder starts in the sound slot that a remote trigger
selected in the source (`MidiSequencer::takeSlot`), and moves what is played in as the source's Live Input does. The
notes play without their expression if the source or the layer bypasses it. A mute lane that mutes ends the layers'
notes there, releases the pedals and lets no note start until it stops, where the pedals go down again as the source
left them. A feeder that comes while it plays, as when the lane's Read is switched on, takes over the pedals that the
source's parts hold down in the layer's own sequence (`m_fedPedals`), so that the mute releases them too. The source's
MIDI sends don't play the layers. A modulator that notes trigger follows the notes from before the inserts.

A note whose velocity varies (velocity variance) passes the layer's velocity range and the modifiers of its own channel
with the velocity it is drawn on each pass (`RenderNote::playsOn`).

The **key switches** and other output events of the source's articulation map go to a layer as they are: its key and
velocity ranges, its transposition, its modifiers and the source's inserts leave them alone, and only the filter's MIDI
channels apply. Those of the parts go to the layers that play one of the notes that select the sound slot (with inserts
to every layer, as what they make of the note isn't known before); those that a remote trigger played into the source
selects go to all of them.

**Automation lanes** on the source play the layers next to the layers' own lanes: controllers, pitch bend and aftertouch
through the filter's MIDI channels (poly pressure transposed), the parameters of its MIDI inserts, and the mute. Its
other lanes, such as an instrument's parameters, stay with the source.

Where the source's mute lane mutes, a pedal that such a lane holds goes up, and down again behind it if the lane still
holds it: the snapshot writes that into the lane (`liftPedal`), after it merged the lane with the parts' controllers.

The source's own mute button and its disabled state silence the layers. In the next block they end the notes and lift the
pedals that the source's parts or lanes hold on them (`RenderChannel::layerMuted`, `MidiSequencer::endLayered`), as a
MIDI track's strip does. The pedals that its lanes play (`RenderChannel::layerPedals`) go up once, and the layer's own
parts play theirs on from there. Unmuted, the layers chase the controllers that went by, the pedals among them. A mute lane whose
Read is switched on during a note ends it where it mutes, too. A layer's mute, solo and disabled state are its
track's, and a solo on the source or on any layer keeps the other layers' notes in place while the solo rules decide
what is heard (the source feeds its layers).

### Splitting

`layered.split` gives each layer's track what the source does with its parts, as far as it fits:

- **MIDI inserts:** those below the divider, which play the parts, before the layer's own there, whose automation lanes
  and quick controls, also other tracks', move with them. Where not all of them fit in the four slots, those that are off stay away first, then the last ones.
  The layer's own bypass becomes own inserts that are off, as the source's still play.
- **The articulation map**, if the track has none. Its key switches go past the inserts on any track, as they do on the
  layers ([midi-effects.md](midi-effects.md)).
- **Automation lanes** of controllers, pitch bend and aftertouch that pass the filter, on the MIDI channel the source
  plays on and transposed, of the parameters of the inserts that went along, and of the mute, but where the track has a
  lane of the same target. The mute lane then mutes the track's channel, not its notes, and stays away if the track's
  mute button is on, which it would override.

The notes and controllers of the copies are on the source's MIDI channel, if it plays on one. `leftOut` names, for each
track, what of this didn't fit, and where the track plays something else than the layer did: the filter's key and velocity
ranges choose the notes before the inserts now, not after them, and own parts of the track go through the source's
inserts and map, too. The layer's transposition and modifiers also come before the inserts, and `leftOut` names the
modifiers. The source's modifiers, drum map and chord following only decide the filter, as for the file (see Files), so
`leftOut` names them, as well as a mute button or a disabled track that silences the source: the copies sound.

### Live input

What is played into the source reaches the layers too: its MIDI input while it monitors or is record-enabled, the chord
pads, `midi.inject` and the editors' acoustic feedback. The source's sequencer plays its input, through its MIDI inserts
above the divider, its input mapping and its modifiers (and through those below it, see above), and each layer's sequencer, which the graph runs after it
(`graph::NodeKind::LayerInput`), takes what passes the layer's filter into its own input, transposed
(`MidiSequencer::takeLayerInput`), and plays it through its own channel's modifiers. The layer remembers where each
note went, so that its note-off, pressure and expression follow it whatever the filter does meanwhile, and a pedal's
release passes every filter. When the source is muted, disabled or gone, or the layer leaves, the notes and pedals held
through it end at the next block. A layer that records takes this input as its own, so only the source should be
record-enabled.

### Copies, presets and archives

`track.duplicate` of the folder makes another layered instrument, when the source is in the folder. A track preset of
the folder (`track.savePreset`) keeps the folder, the source, also one outside it, and the layers with their filters,
and `track.addFromPreset` adds them all; `track.loadPreset` refuses such a preset, as it gives existing tracks a sound.
`track.export` and `track.import` keep a layered instrument whose folder and source are among the tracks. Freezing works
on each layer, and an export of the group channel has the whole instrument; a MIDI export of the source has the notes.

### Files

The layered instruments are in GNUbase's entry of the project file (`layered`). The DAWproject part of the file holds
the folder as a group track with the layers as instrument tracks in it, each with copies of the source's parts (the
filter applied as the source plays the notes, and the notes and their pressure transposed), so that other applications get the layer's
notes; the source stays as a MIDI track next to them. A copy keeps the part's own velocity and transposition, but not the
source track's modifiers, drum map or chord following, which only the filter's decision used; it is on the source's MIDI
channel, if the source plays on one. The layers' tracks also get copies of the source's automation lanes that play them
(controllers, pitch bend, aftertouch and the mute), as with `layered.split`. The notes are those before the source's MIDI
inserts, without key switches, as for every other MIDI and instrument track in the file: DAWproject has no MIDI inserts
and no articulation maps, and the parts there stay the ones the user wrote (`midi.merge` makes parts of what the inserts
play). A file without the entry loads as that folder of tracks, and the layers then
play their own copies. Files from before this feature have no `layered` list.

## In the inspector

The section Layered Instrument shows for the folder, the source and each layer: a block per layer with its name, its
lowest and highest key and velocity and its transposition, whose drags are one undo step, Delete, which removes the
layer with its track, and Add Layer, which adds one without an instrument for its own track's inspector to choose. A
range's end that passes the other one takes it along. With instrument tracks selected that are in no layered instrument,
Create makes one of them, with the selected MIDI track as the source if there is one. The mixer shows the layers'
channels, which play into the folder's group channel, in the layers' order. Sixteen buttons switch the MIDI channels
that a layer plays, at least one.

## Not yet

- With an insert or a mute lane on the source (`RenderChannel::layerFeed`), the length compression of the layer's own
  channel doesn't apply, nor does a note's expression after its note-off, while it fades.

Modulators don't come into it: only tracks with an audio channel have them (reference manual p. 1069), so the source, a
MIDI track, has none, and they don't move the parameters of MIDI inserts ([modulators.md](modulators.md)).

## Checks

`tests/layered_tests.cpp`: the folder, source and layers `layered.create` makes; every filter (key, velocity, channel,
transposition and its limits) on a part's notes at the same samples, through the source's modifiers and the layers' own; filter changes, also while notes and a pedal are held (no note or pedal hangs); the mute button and solo; adding,
moving, replacing and removing layers, each one undo step and undone and redone; `track.remove` and `track.removeEmpty`;
`layered.split`, which gives the instruments the same messages through an insert, an articulation map and lanes, moves
quick controls, with either rack bypassed and with a divider that makes room, and what it leaves out; saving and loading, and the file read without GNUbase's entry; drum machines as layers rendering
sound that matches a golden file, bit-identical with 1, 2 and 8 processing threads; live input through the filters, its
note-offs and pedals after a filter change, with the source muted and a layer removed; the source's inserts on its
parts and its input, also with a layer's delay, a filter change, an insert that goes while a note is held and one that
comes on the layer's own channel; rendering in place and freezing a layer through them; Live Input and the sound slot
that a remote trigger selected; key switches; varied velocities; the source's automation lanes, and pedals held over
its mute by its parts and its lanes; notes and pedals that end with the source's mute button, its disabled track and a
mute lane that comes during them; bit-identical renders through inserts; duplicating, presets and archives. `tests/rtcheck_tests.cpp` adds, filters, moves and removes layers while they play and get live input, also through an insert and a mute lane.
`tests/layered_ui_tests.cpp` makes and edits one in the inspector.
