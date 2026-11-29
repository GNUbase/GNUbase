# MIDI output

A MIDI track can play to a hardware MIDI output port instead of an instrument track (#2173, reference manual p. 349),
directly or through a MIDI device, and so can the metronome's MIDI click.

- **Routing.** `channel.set` `midiPort` names the port by its key in the user setting `midi.portSettings`:
  `backend/out/id`, with the backend and id that `midi.ports` lists (`dummy/out/Synth`, `winmm/out/USB MIDI`). Empty,
  the default, plays to no port. A MIDI channel plays to an instrument (`output`) or to a port, not both: setting one
  clears the other, and giving both in one call is refused. Only MIDI channels have it. `project.get` shows it with the
  channel, the project file keeps it in GNUbase's entry, and undo takes it back. A port that isn't connected keeps the
  routing and plays nothing.
- **Through a MIDI device** (p. 1113). A device has an optional `output`, the port it is connected to
  (`midiDevice.set` `output`, the key as above, empty for none; [midi-devices.md](midi-devices.md)). A MIDI track that
  names the device (`channel.set` `device`) and plays to neither an instrument nor a port of its own plays to the
  device's output, on the track's MIDI channel. This is GNUbase's form of the reference's choice of the device in the
  Output Routing: the track's own instrument or port comes first. A change of a device's output takes the tracks along
  at once, and the notes they held on the old port end there.
- **The MIDI click** (`metronome.set` `midi` `port`, [metronome.md](metronome.md)) plays to a port instead of an
  instrument: the two replace each other. It goes after the channels, with the same timing.
- **MIDI > Reset** (p. 351), the panic button: `midi.reset` sends All Notes Off (CC 123) and Reset All Controllers
  (CC 121) on all 16 MIDI channels to every open output, at once, from the command thread.
- **The events** are the ones the track's channel sends to an instrument: its parts' and its input's, after its MIDI
  modifiers, inserts and mute, on the track's MIDI channel (`midiChannel`, [mixer.md](mixer.md)), with the note-offs it
  sends where playback stops or jumps, and its program, bank, MIDI volume and pan. They become MIDI 1.0 messages as
  `midi.capture` shows them (`MidiTap::toMidi1`). A channel that leaves a port, routed elsewhere or removed or with
  another project loaded, ends the notes it started there in the first block without it, except those another
  channel on that port still holds (`MidiPorts::release`), as tracks that leave an instrument do.
- **Timing.** After the graph processed a block, the audio thread queues each port channel's events, lock-free and
  without allocating, in the order of the channels (`MidiPorts::send` in `src/engine/audio/midiports.h`): each at the
  host time of the block's start plus its frame offset and the device's output latency, as it reported it last
  (`audio.updateLatency`), so it sounds with the audio of
  its frame. A sender thread, woken by a semaphore release that never blocks, passes them on to the port
  (`midi::Output::send`), whose backend sends each at its time. The times come from the frame offsets alone, so they are
  the same for any number of processing threads. What the queue (4096 messages) can't take is dropped.
- **Ports.** A routing that names a port gives its key an output slot for good, which lists the MIDI ports if no midi
  command has yet (`MidiPorts::outputSlot`). The port opens then if it is there, and otherwise once it is plugged in:
  `midi.refresh`, which runs on its own when a backend's ports change, opens the slots' ports that came and closes
  those that went, so a port plugged in after the routing plays at once and one that went and came back opens again.
  Meanwhile what the slot gets is dropped. The outputs close with the engine.

Tests: `tests/midioutput_tests.cpp` plays MIDI tracks to a dummy loopback port through the dummy device, offline, and
checks the messages' times, the output latency and MIDI channel, that one and four processing threads give the same
messages at the same times, the note-offs of a channel that leaves the port, a port that isn't connected, undo, saving
and loading, and the routing's rules; a port plugged in after the routing, and one unplugged and plugged in again,
whose earlier outputs the dummy backend keeps silent as a real device does; a track playing through a device's
output, an instrument coming first and the note ended when the device loses its output; the MIDI click on a port with
its MIDI channel and 50 ms notes, and its rules; and `midi.reset`.

Not yet:
- The inspector's and the track list's choice of a port or a device in the Output Routing, and the MIDI device
  manager's Output.
- MIDI sends to a port.
- MIDI > Reset for the instruments inside GNUbase, its menu item, and Reset on Stop (p. 1610).
