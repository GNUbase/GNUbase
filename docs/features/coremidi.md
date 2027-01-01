# CoreMIDI

macOS MIDI ports through CoreMIDI (`src/platform/midi/coremidi.cpp`, backend `coremidi`, #41). The port model and the
other backends are in [architecture.md](../architecture.md#midi-ports).

- **Ports.** CoreMIDI's sources are inputs and its destinations outputs: devices, the IAC driver's buses and the virtual
  sources and destinations of other applications. A port is listed by its display name ("IAC Driver Bus 1"), and its id
  is the endpoint's CoreMIDI unique id, which stays the same across runs. A port's `midi2` is set when the endpoint
  speaks MIDI 2.0 (CoreMIDI's protocol property).
- **Universal MIDI Packets.** Every supported macOS (11 and later) has CoreMIDI's UMP interface, so ports use it only:
  an input port of an endpoint that speaks MIDI 2.0 (`PortInfo::midi2`) uses the MIDI 2.0 protocol, so its messages
  reach the engine at full resolution
  ([windows-midi-services.md](windows-midi-services.md#midi-20-messages)), and the other inputs and the output ports use
  MIDI 1.0; CoreMIDI translates for endpoints of the other protocol. Channel messages are UMP type 2 (MIDI 1.0) or type
  4 (MIDI 2.0), system common and real-time messages type 1; `src/platform/midi/ump.h` reads them all. Beside the packet
  each message has its MIDI 1.0 translation: a program change with a valid bank becomes bank select MSB and LSB before
  the program change, a registered or assignable (RPN or NRPN) controller becomes its four control changes, and a note-on
  with a 16-bit velocity below 512 becomes velocity 1. SysEx comes in as
  data packets of type 3 ([sync.md](sync.md#sysex-input-and-output)).
- **Time.** CoreMIDI stamps input with mach absolute time; the backend turns it into host time. The two clocks drift
  apart by the time the Mac slept, so each conversion reads both clocks. Outputs stamp what is sent for later with its
  mach time and leave the scheduling to CoreMIDI. It doesn't tell when a message is out, so before a port closes on
  quitting, `flush` waits until 10 ms after the last one is due (#2944).
- **One client.** The process has one CoreMIDI client, since CoreMIDI advises against disposing clients. It starts with
  the first listing or port, so an engine that never uses MIDI leaves CoreMIDI alone. Its notifications arrive on the
  run loop of a thread of its own; each setup change makes every CoreMIDI backend that has listed or opened ports
  report changed ports, shortly after the listing changed. A backend joins the client's notifications with its first
  listing or port, not when it is constructed, so a change handler set before that is never read on the client's
  thread while it is set (#356). CoreMIDI sends all of a process's notifications to the run loop of its first client,
  so tests that create CoreMIDI clients of their own list the backend's ports first.
- **Tests:** `src/platform/midi/ump.cpp`'s translation has a `[unit]` test in `tests/mididevice_tests.cpp` that runs on
  every platform with the same packets the CoreMIDI test sends. The macOS-only tests in the same file check the port
  contract against a loopback of virtual ports the test creates itself (a virtual destination that passes everything
  on to a virtual source of the same name), check that ports are noticed coming and going, and also loop through "IAC
  Driver Bus 1" when the IAC driver is enabled (Audio MIDI Setup). The IAC bus is shared with other applications, so
  the contract ends every note it sends with a note off (#357). Another test checks that a backend that hasn't listed
  yet hears of no setup change. A virtual MIDI 2.0 source checks the `midi2` flag, the translation to MIDI 1.0 of a
  note-on's attribute, a program change with a bank, an RPN and an NRPN, and a low-velocity note-on. The hidden
  `[hardware]` contract test covers CoreMIDI too, e.g. with `GNUBASE_TEST_MIDI_LOOPBACK="IAC Driver Bus 1"`.
