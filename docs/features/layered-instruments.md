# Layered instruments

A layered instrument (#1854) plays several instruments, samplers and drum machines from one MIDI track. It is not in
the reference manual; it follows the layer idea of the other workstations and the folder of instrument tracks, with the
difference that the MIDI lives once, on one track.

## In the engine

A layered instrument is made of tracks that already exist in the project, so the mixer, routing, automation, freezing
and undo work on them as they always did:

- a **folder track with a group channel** (the layered instrument's channel, which names it in the commands: its track
  id is `folder`). It sums the layers, so the mixer shows the layers' channels under it, folded like a group;
- the **source**, a MIDI track in the folder, which holds the parts, controllers and automation that every layer plays;
- the **layers**, instrument tracks in the folder (a plugin, the sampler, the drum machine, any instrument), in order.
  Each plays through the group channel. A layer's level, pan, mute and solo are its channel's (`channel.set`); a layer
  track's own parts play on it too, as on any instrument track.

Each layer has a **filter** on what it receives from the source: `keyLow` to `keyHigh` (0 to 127), `velocityLow` to
`velocityHigh` (MIDI 1.0 velocities, 1 to 127), the MIDI `channels` (1 to 16) and a `transpose` in semitones, which is
added to a note that passes and plays nothing beyond 0 to 127. The key and the velocity are those of the note as the
source plays it, after the source's MIDI modifiers, its drum map and the chord track; the layer's own modifiers apply to
the notes it plays. Controllers pass by their MIDI channel (poly pressure follows its note, or the key it names plus the
transposition); SysEx and program changes without a channel pass.

| Command | What it does |
|---|---|
| `layered.create` | A folder with a group channel, the source (an existing MIDI track as `source`, or a new one in the folder) and existing instrument tracks as `layers`, which move into the folder |
| `layered.list` | The layered instruments: `folder`, `source` and the `layers` with track, channel and filter |
| `layered.addLayer` | A new layer: an existing instrument `track`, which moves into the folder, or a new track playing `instrument`; at `index`, with the filter's parameters |
| `layered.removeLayer` | Removes a layer with its track, or with `keepTrack` the layer alone |
| `layered.moveLayer` | Reorders the layers; they sum in that order |
| `layered.replaceLayer` | Changes the layer's instrument (`channel.set` `instrument`), keeping its filter, level, pan and place |
| `layered.setLayer` | Changes the filter |
| `layered.split` | Back to separate instrument tracks: each layer's track gets copies of the source's parts with the notes and controllers its filter lets through, transposed; the source goes, the folder stays |

Each is one undo step and emits `layered.changed` with the whole list (also on undo and redo, and when `track.remove`
takes a layer away; removing the source or the folder takes the layered instrument away). `project.get` has the list as
`layered`. `track.removeEmpty` keeps the tracks of a layered instrument: layers have no parts of their own.

### How it plays

The render snapshot compiles the source's parts once for every layer, into the layer's channel, through its filter: a
note is decided by its start, with its length and its note-off. The layer that gets a note plays it from its note-on to
its note-off whatever the filter does meanwhile, so no note hangs; a note whose layer's filter no longer lets it pass
ends when the sequencer receives the new snapshot, as any note that is removed while it sounds does. Every layer gets a
note at the sample the source's note has, as it has in the source, and layers run in parallel and sum in the group
channel in layer order, so renders stay bit-identical for any number of processing threads.

The source's own mute button and its disabled state silence the layers; a layer's mute, solo and disabled state are its
track's, and a solo on the source or on any layer keeps the other layers' notes in place while the solo rules decide
what is heard (the source feeds its layers).

### Files

The layered instruments are in GNUbase's entry of the project file (`layered`). The DAWproject part of the file holds
the folder as a group track with the layers as instrument tracks in it, each with copies of the source's parts as the
layer plays them (the filter applied and the notes transposed), so that other applications play the same notes; the
source stays as a MIDI track next to them. A file without the entry loads as that folder of tracks, and the layers then
play their own copies. Files from before this feature have no `layered` list.

## Not yet

- Live input (`midi.inject`, MIDI thru, recording) reaches the source's own output only, not the layers.
- Track presets, freeze, export and MIDI export of a whole layered instrument, and `track.duplicate` of its folder,
  treat it as the folder of tracks it is; duplicating the folder doesn't make a second layered instrument.
- Pattern events and an articulation map's key switches are not passed on to the layers (`layered.split` and the file
  leave pattern events out).
- The inspector's layer list with a key and velocity range editor, and the layer channels in the mixer.

## Checks

`tests/layered_tests.cpp`: the folder, source and layers `layered.create` makes; every filter (key, velocity, channel,
transposition and its limits) on a part's notes at the same samples; filter changes; the mute button and solo; adding,
moving, replacing and removing layers, each one undo step and undone and redone; `track.remove` and `track.removeEmpty`;
`layered.split`; saving and loading, and the file read without GNUbase's entry; drum machines as layers rendering
bit-identical sound with 1, 2 and 8 processing threads. `tests/rtcheck_tests.cpp` adds, filters, moves and removes
layers while they play.
