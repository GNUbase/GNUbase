# Windows MIDI Services

MIDI ports through [Windows MIDI Services](https://microsoft.github.io/MIDI/) (`src/platform/midi/wms.cpp`, backend
`wms`, #1871), the MIDI 2.0 API of newer Windows 11 versions, in place of WinMM. How MIDI 2.0 packets pass every port is
below too. The port model and the other backends are in [architecture.md](../architecture.md#midi-ports).

**Experimental and off by default.** The API, `Windows.Devices.Midi2`, becomes a part of Windows in 2027; its interfaces
are final since its Preview 15. The backend's declarations of them match the API's published definitions, and its tests
run against a stand-in for the API. It hasn't run against the API itself yet, so it only plays where the user chooses it.

## Choosing it

- The user setting `midi.windowsMidiServices`, Windows MIDI Services on the studio setup's MIDI Port Setup page,
  makes GNUbase list the `wms` ports instead of the `winmm` ones. Both see the same devices, so only one of them is
  used (`Backend::replaces`).
- Where Windows doesn't have the API, where the user of this Windows chose its older MIDI interfaces, or where the
  service doesn't start, WinMM stays. Each `midi.refresh` tries again.
- `windowsMidiServices` in `midi.ports` tells which one is in use, `off`, `used` or `unavailable`, and the setup page
  shows it beside the switch. Other systems have neither.
- The two backends have different port ids, so port settings and the tracks' MIDI inputs and outputs are chosen again
  after a switch. The other backend's come back with it.

GNUbase doesn't ship the API. Its preview package may be shipped with an application, but only by a developer who agrees
to its terms, and the copy has to go once Windows has its own.

## Ports

- An **endpoint** is a device or an application's virtual device, with up to 16 groups of 16 channels. A port is one
  group in one direction. An endpoint's function blocks tell which groups it uses and how; blocks that are off don't
  count. A USB device without function blocks has group terminal blocks instead, and an endpoint with neither gets a port
  each way on its first group.
- **Names** are the endpoint's ("Keys"), with the group and its block where there are several ports: "Synth (Group 2,
  Main)". The user of this Windows can rename endpoints.
- **Ids** are the endpoint's device id and the group (`… group 2`), which stay across renames, reconnects and restarts.
- **`midi2`** is set for the ports of endpoints that speak Universal MIDI Packets themselves, but not where these carry
  MIDI 1.0: a function block that stands for a MIDI 1.0 connection, such as an interface's DIN output, a group terminal
  block with the MIDI 1.0 protocol, or an endpoint configured for MIDI 1.0. Outputs without it send MIDI 1.0 messages,
  as the service passes packets to such endpoints without translating them. A port that is open follows its block when
  the device declares it later. The service translates for devices that aren't UMP endpoints.
- **Changes.** The API's watcher reports endpoints that come, go or change. A device may declare its function blocks
  only some time after it came, so its ports can change then. `PortInfo::device` counts how often an endpoint went, so
  ports of one that came back between two listings open again.
- The service's diagnostic endpoints aren't listed, except by a test.

## Connections

The backend starts one session, named GNUbase, with its first listing. All open ports of an endpoint share one
connection, which closes with the last of them. Packets come through the API's raw callback, which doesn't allocate, on
one of its threads; the backend hands each message to the inputs of its group.

The service stamps with the performance counter, which host time counts in too. Outputs give the service the time a
message is due and it sends it then. It doesn't tell when that happened, so `flush` waits until 10 ms after the last one
is due, as with CoreMIDI.

## MIDI 2.0 messages

This holds for every backend whose ports speak MIDI 2.0: this one, [CoreMIDI](coremidi.md)'s inputs and the dummy
backend's MIDI 2.0 loopbacks.

- `audio::MidiMessage` has the MIDI 2.0 channel voice packet that a message came as (`packet`), beside its translation to
  MIDI 1.0 (`bytes`), which the chord pads, remote controls and MIDI Learn read. `src/platform/midi/ump.h` converts.
- **Into the engine**, a packet keeps its resolution: 16-bit velocities, 32-bit controllers, pitch bend and pressure
  (`MidiTap::toEvent`), which is what notes and controllers have ([midi.md](midi.md)). Program changes with a bank and
  registered and assignable controllers become their MIDI 1.0 control changes.
- **Per-note controllers** 7, 10, 11, 74 and 77 and the per-note pitch bend (48 semitones each way) are the note's
  expression: volume, pan, expression, brightness, vibrato and tuning ([note-expression.md](note-expression.md)). They
  need no MPE input. MIDI 1.0 doesn't have them, so they have a packet and no bytes.
- **Out of the engine**, a port that speaks MIDI 2.0 gets the events at full resolution, with a note's tuning, pressure
  and brightness per note. Other ports get the MIDI 1.0 translation, those three on the note's channel as MPE has them.
- `midi.monitor` returns a message's `packet` with its `bytes`.

## Not yet

- A run against the real API, with its loopback endpoints and a MIDI 2.0 device; then the backend can become the default
  where Windows has it.
- Registered and assignable controllers (RPN and NRPN) as MIDI 2.0's own messages: they pass MIDI 2.0 ports as four
  control changes with 14 bits, in and out. Per-note management messages: ports neither read
  nor send them. Only plugins get them, and the per-note pitch bend range, from the plugin hosts.
- SysEx, as in every backend; other per-note controllers, which no note expression has; a note's volume, pan, vibrato
  and expression to an output; a device's own per-note pitch bend range.
- CoreMIDI's outputs send MIDI 1.0 packets.

## Tests

- `tests/midi2_tests.cpp`, on every platform: reading packets of every type, packets for MIDI 1.0 and 2.0 ports,
  recording a 16-bit velocity, a 32-bit controller and per-note controllers unchanged from a MIDI 2.0 loopback, playing
  to one, a program change with its bank too, and the choice between a backend and the one it replaces.
- `tests/mididevice_tests.cpp`, on Windows, with a stand-in for the API (`tests/testutils/fakewms.h`): the port
  contract; ports, names and ids by function and group terminal blocks; messages by group over one connection; MIDI 1.0
  packets where a block or the endpoint speaks MIDI 1.0, also once an output is open; devices that come, change, go and
  come back; and Windows without the API or set to its older interfaces.
- One test there uses the real API: the port contract and MIDI 2.0 messages through the service's diagnostic loopback
  endpoints. It skips where Windows doesn't have the API.
- `tests/studiosetup_tests.cpp`: the switch and what it shows.
