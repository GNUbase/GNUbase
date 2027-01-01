# MIDI output

A MIDI track can play to a hardware MIDI output port instead of an instrument track (#2173, reference manual p. 349),
directly or through a MIDI device, and so can the metronome's MIDI click.

- **Routing.** `channel.set` `midiPort` names the port by its key in the user setting `midi.portSettings`:
  `backend/out/id`, with the backend and id that `midi.ports` lists (`dummy/out/Synth`, `winmm/out/USB MIDI`). Empty,
  the default, plays to no port. A MIDI channel plays to an instrument (`output`) or to a port, not both: setting one
  clears the other, and giving both in one call is refused. Only MIDI channels have it. `project.get` shows it with the
  channel, the project file keeps it in GNUbase's entry, and undo takes it back. A port that isn't connected keeps the
  routing and plays nothing.
- **MPE.** A port can have an MPE zone (`midi.setPort` `mpeOutput`), in which each note that plays there gets a MIDI
  channel to itself: [note-expression.md](note-expression.md), "MPE output".
- **Inspector and track-list choices.** Output Routing lists instrument tracks, visible connected output ports by their
  display names, and installed MIDI devices. Choosing a device clears the track's direct output and port so it plays
  through that device; choosing Not Connected clears all three. Shift+Alt applies the choice to every selected MIDI
  track in one undo step, including when the shown track already has that output. Audio and instrument tracks are left
  alone. In the track list, using an unselected row's chooser with Shift+Alt changes only that row, as in the mixer, and
  keeps the selection. An unavailable selected port or missing device stays listed. MIDI port and device setting events
  update the lists; level changes use the existing project state and cached ports, without new project reads. MIDI send
  slots offer the same visible output ports alongside Track Output and instrument tracks, on MIDI and instrument tracks.
  The track list's MIDI-only `output` control is available in Track Controls Settings; its choices also update the
  device patch list.
- **Device manager Output** (p. 1113). The selected device's Output chooser assigns its port through `midiDevice.set`.
  It follows port display names, connection changes and external device edits, retains an unavailable assigned port, and
  is disabled without a device. Selecting another device shows that device's output. Closing the manager removes its
  port-event subscription.
- **Through a MIDI device** (p. 1113). A device has an optional `output`, the port it is connected to
  (`midiDevice.set` `output`, the key as above, empty for none; [midi-devices.md](midi-devices.md)). A MIDI track that
  names the device (`channel.set` `device`) and plays to neither an instrument nor a port of its own plays to the
  device's output, on the track's MIDI channel. This is GNUbase's form of the reference's choice of the device in the
  Output Routing: the track's own instrument or port comes first. A change of a device's output takes the tracks along
  at once, and the notes they held on the old port end there.
- **MIDI sends** (reference manual p. 1106). A MIDI or instrument track's send slot takes a MIDI output port key as its
  `output` (`channel.set` `midiSends` `slots`), beside the existing instrument channel id or 0 for Track Output. Each
  send plays its effect's events to that port alongside the track's main output, with controllers, pitch bend and
  pressure, before or after the modifiers and inserts according to Pre. A send to the track's own port merges with the
  main output, so its controllers arrive once. Port sends follow the track's mute button, mute automation, solo and
  disable state through their own MIDI strip. Each send keeps its notes independently on the port: removing, bypassing,
  switching off or rerouting it ends the notes it started there, except those another source still holds. Note-offs left
  over from a previous destination cannot end another source's notes on the new port. Timing, disconnected ports and
  hot-plug use the same sender as direct routing. Undo and project files keep the port output; removing the effect
  clears it. MCP `channel_set` and Lua `gnubase.channel.set` accept the same output.
- **The MIDI click** (`metronome.set` `midi` `port`, [metronome.md](metronome.md)) plays to a port instead of an
  instrument: the two replace each other. It goes after the channels, with the same timing.
- **MIDI > Reset** (p. 351), the panic button: `midi.reset` sends All Notes Off (CC 123) and Reset All Controllers (CC
  121) on all 16 MIDI channels to every open output, at once, from the command thread. At the next audio block it ends
  the notes every instrument holds and sends the same controllers directly to it, past track modifiers, effects and
  mute. Notes held on output ports also receive their own note-offs through the sender at that block, besides the
  controller resets, so a device that ignores All Notes Off still ends them. Built-in instruments also reset their
  voices and controller state. MIDI sequencers, inserts and sends forget their held notes, so an arpeggiator cannot
  restart a note after reset. Tracks discard deferred controllers kept while muted, and MIDI sends forget their note
  ownership. Reset leaves the project, playback position and effect parameters alone. In a stopped block, reset
  suppresses controller chase, so Return to Start cannot immediately restore the controllers just reset; a later locate
  or playback start chases normally. The project window's MIDI menu runs the same command as MCP `midi_reset` and Lua
  `gnubase.midi.reset()`.
- **Reset on Stop** (pp. 352, 1610), the MIDI preference `midi.resetOnStop`, is off by default. Activate it on the
  Preferences MIDI page to request that reset when playback or a count-in stops. Both Stop and Start/Stop use it,
  including a stop followed by a restart before another audio block. Automatic stops, such as Stop after Automatic Punch
  Out, reset on the first stopped block. With the preference off, stopping still ends notes as before and puts back
  only the pedals, modulation and pitch bend that playback left away from rest ([playback.md](playback.md)). Automatic
  resets queue hardware messages through the same sender as playback; the audio thread never opens ports, locks or
  sends to the hardware itself.
- **The events** are the ones the track's channel sends to an instrument: its parts' and its input's, after its MIDI
  modifiers, inserts and mute, on the track's MIDI channel (`midiChannel`, [mixer.md](mixer.md)), with the note-offs it
  sends where playback stops or jumps, and its program, bank, MIDI volume and pan. They become MIDI 1.0 messages as
  `midi.capture` shows them (`MidiTap::toMidi1`); a port that speaks MIDI 2.0 gets them at full resolution instead
  ([windows-midi-services.md](windows-midi-services.md#midi-20-messages)). A channel that leaves a port, routed
  elsewhere or removed or with another project loaded, ends the notes it started there in the first block without it,
  except those another channel on that port still holds (`MidiPorts::release`), as tracks that leave an instrument do.
- **Drum sounds** (reference manual pp. 1236, 1238): a MIDI or instrument track's drum map sound whose output
  (`drumMap.set` sounds' `output`) names something of its own plays there instead of on the track's output, a port or an
  instrument: a MIDI output port by its key, as `channel.set` `midiPort` takes it, or an instrument track's channel as
  its decimal id, as `channel.set` `output` takes it. Default (empty), the track's own port or the track's own instrument
  plays on the track's. Each note carries its sound's output through the render snapshot and sequencer, independently
  of its played pitch and MIDI channel. Sounds that share an O-note and channel keep their own outputs, including after
  the track's MIDI modifiers, global transposition or an articulation slot changes the note's pitch or channel. Poly
  pressure and note expression, including MIDI expression points, follow the note too; part controllers and programs
  stay on the track's output. MIDI thru and the drum editor's auditions take the same way. Output indices become stable
  slots on the command thread, before the audio thread runs: a port's slot is its MIDI port slot plus one, an
  instrument's is a base above those plus its index, which the keys keep for good; the sequencer uses a fixed pool for
  notes on outputs, without allocating. The channel's strip, or its instrument channel for an instrument track, takes
  the events with an output index out of what the channel plays (`SoundPortEvents`); the sender selects the port ones by
  that index, and a `SoundTap` node per sound and instrument (graph::NodeKind::SoundOutput) carries the instrument ones
  to that instrument's channel in the graph, with the output index cleared. A note-off retains the output of its
  note-on after a sound's output changes, including a note that started on the track's instrument or port and one whose
  old port another sound still uses. When the last of a track's sounds leaves a port, its held notes end there at the
  next block; when a sound leaves an instrument, its `SoundTap` goes and the instrument ends the notes it held there at
  the next block, except those another staying sound, send or track still holds there. `drumMap.audition` plays on a MIDI
  output port only, and refuses a sound whose output names an instrument.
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
  Meanwhile what the slot gets is dropped.
- **Quitting** (#2944). The outputs close with the engine, also during playback. Once the audio device has stopped,
  `MidiPorts` sends what is still queued, then the note-offs and pedal releases (CC 64, 66 and 69) of what each output
  holds, which it knows from what it sent there, due 10 ms after the last message, as ports that schedule by time may
  swap messages due at the same time. It then waits, a second at most, until the ports have sent it all
  (`midi::Output::flush`), as a port that closes drops what is due later.

Tests: `tests/midioutput_tests.cpp` plays MIDI tracks to dummy loopback ports through the dummy device, offline, quits
during playback with a note and a pedal held, and
checks the messages' times, the output latency and MIDI channel, that one and four processing threads give the same
messages at the same times, the note-offs of a channel that leaves the port, a port that isn't connected, undo, saving
and loading, and the routing's rules; a port plugged in after the routing, and one unplugged and plugged in again, whose
earlier outputs the dummy backend keeps silent as a real device does; a track playing through a device's output, an
instrument coming first and the note ended when the device loses its output; the MIDI click on a port with its MIDI
channel and 50 ms notes, and its rules; `midi.reset`; and drum sounds on a port of their own, from the parts and from
MIDI thru, not on the track's instrument, a sound on the track's own port, a sound's own MIDI channel, independent
outputs for sounds sharing a note and channel in playback and MIDI thru, modifiers, global and articulation
transposition keeping the sound's output, the original output retained when a sounding note's map changes, also on an
instrument and a port another sound still uses, live transposed notes, muting every output, MIDI inserts preserving the
output, MIDI expression points keeping their sound's port after transposition with a shared key and channel, and the
note-off of a sound that leaves its port, and `drumMap.audition` sending a sound's O-note on its channel to its own
port, or to the Drum Map Setup's Output pop-up's port for a Default sound (reference manual p. 1236, the setup's
auditioning), a muted sound playing nothing, and a note-off given the port, channel and note the note-on sent ending
exactly those without reading the map, so a note ends as it started when its sound changes meanwhile. A drum sound whose
output names an instrument track's channel plays there, not on the track's instrument, on a MIDI and on an instrument
track alike, and one that names the track's own instrument plays there once, as Default would; a sound that leaves an
instrument ends its sounding notes there at the next block while another of the track's sounds stays there; an
instrument track's sound plays on a MIDI output port of its own; and `drumMap.audition` refuses a sound whose output
names an instrument.
`tests/rtcheck_tests.cpp` also covers live drum notes sharing a pitch on
separate ports, transposition, graph changes and mute without allocating.

Port send tests in `tests/midioutput_tests.cpp` cover MIDI and instrument tracks, sample timing, Pre, controllers, mute,
a send to the track's own port, deterministic processing, rerouting and bypass with shared notes, undo and project
files. `tests/rtcheck_tests.cpp` covers port sends and rerouting without allocating or locking.
`tests/mcptools_tests.cpp` and `tests/lua/midi.lua` cover the generated bindings; `tests/inspector_tests.cpp` checks
displaying an output port set through the engine API.

Chooser tests in `tests/inspector_tests.cpp` cover named ports, hidden ports, installed devices and their patch lists,
Shift+Alt routing with one undo step, reselecting the current port for all selected MIDI tracks, unplugging and
reconnecting an assigned port, and send-port choices on MIDI and instrument tracks. `tests/mididevices_ui_tests.cpp`
covers the manager's Output chooser, changing devices, external edits, unavailable ports and the empty-device state.
`tests/tracklist_tests.cpp` covers the MIDI-only Output Routing control in settings, port display names and visibility,
installed and missing devices, device patches, instrument destinations, Not Connected, hot-plugging, Shift+Alt changes
limited to selected MIDI tracks when the row is selected, using an unselected row with no MIDI track selected or with
another MIDI track selected, undo as one step, reselecting the current port, keyboard modifiers, quick choices while the
engine is held, and level-only changes without whole-project reads. The drum sound list's and the Drum Map Setup's
Output choosers, which `midiOutputPortChoices` in `src/ui/mixer.cpp` fills from the same `midi.ports` answer, are
covered in `tests/drumeditor_ui_tests.cpp`.

Reset tests in `tests/midioutput_tests.cpp` cover explicit note-offs for held port notes alongside all 32 controller
resets, both with Reset on Stop and manual reset during playback; held instrument notes on different channels; reset
controllers on all 16 channels, bypassing MIDI effects, clearing arpeggiators in inserts and pre sends, new input after
reset, deferred sustain on muted tracks, and Reset on Stop enabled and disabled through Stop and Start/Stop, including
an immediate restart, automatic punch out, a cancelled count-in and Return to Start with a held sustain controller.
`tests/preferences_tests.cpp` covers the preference's display and editing on the MIDI page. `tests/mainmenu_tests.cpp`
clicks MIDI > Reset in the real app. `tests/mcptools_tests.cpp` and `tests/lua/midi.lua` check instrument resets through
the generated bindings. The MIDI effects case in `tests/rtcheck_tests.cpp` also covers manual reset and Reset on Stop
without allocating or locking.

Not yet:
- MIDI effects keep their existing voice matching by channel and pitch. Equal notes on different sound outputs can
  merge inside an effect; separating those effect voices by output is separate work.
