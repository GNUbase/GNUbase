# Syncing several computers over the network

Decision of the spike #199. Status: decided, nothing built. It follows the reference manual, pp. 1515–1525. It rests on the manual, the documentation and headers of the technologies below and GNUbase's code; no prototype was built and no latency measured.

## Question

The reference links several computers through their digital audio cables: transport and timecode in one bit of an audio channel, up to 16 MIDI ports, and the other channels for audio. Its uses are (pp. 1522–1525) playing and stopping several computers together, mixing one computer's tracks on another one, instruments on a second computer, and more tracks or plugins than one computer can play. Should GNUbase have something like it, over the network?

## Decision

1. **No link over digital audio cables.** It needs audio interfaces with digital ports and bit-exact drivers on every computer, its protocol, as far as we know, isn't published, so GNUbase couldn't join the reference's computers with it, and an ordinary network cable carries far more.
2. **No network protocol of our own.** Discovery, clock synchronization, lost packets and firewalls are most of the work, and others have done it.
3. **Transport and tempo: Ableton Link (#1853).** It finds computers by itself, has no master, as the reference's link has none, and works with other applications.
4. **Audio: Link Audio**, as an optional feature after the first release. It is part of the Link library that #1853 brings, under the same GPL-2.0-or-later license, so it needs no new dependency.
5. **MIDI: the operating systems' network MIDI**, which shows up as ordinary MIDI ports: CoreMIDI's network session, Windows MIDI Services' network ports ([features/windows-midi-services.md](features/windows-midi-services.md)), and RTP-MIDI services on Linux that make ALSA ports. GNUbase needs nothing for it but its MIDI ports.
6. **For sample-exact work, a network audio driver.** Computers whose interfaces share a clock, over Dante, AVB or AES67, or NetJACK through the JACK backend, exchange audio through ordinary device ports and busses. MIDI timecode ([features/sync.md](features/sync.md)) or Link starts them together.

## What was compared

| | Finds peers | Transport | Audio | Common sample clock | Work in GNUbase |
|---|---|---|---|---|---|
| Digital cable, as the reference | no, cabling | yes | 24-bit channels of the cable | yes, word clock | all of it, with a protocol of our own |
| Link and Link Audio | yes | tempo, beats, start and stop | mono or stereo channels, 16 bits | no | sending and receiving channels, resampling |
| NetJACK2 | yes | JACK's | uncompressed | yes, the main computer's | none: the JACK backend's ports |
| Dante, AVB, AES67 drivers | yes | no | uncompressed, 24 bits | yes | none: a device driver's ports |
| MTC over network MIDI | by the system | timecode | no | no | none: exists |
| Our own protocol | to be written | to be written | anything | no, unless we also sync clocks | the most |

What Link Audio means for GNUbase, from its header (`ableton/LinkAudio.hpp`):

- A sink announces a named channel and sends only while somebody listens. A source gets buffers of interleaved 16-bit samples, 1 or 2 channels, each with its sample rate, tempo and place on the session's beats.
- Committing a sink's buffer is real-time safe. Sources call back on Link's own thread, so a lock-free queue has to carry their buffers to the audio thread.
- A stereo channel at 48 kHz is 1.5 Mbit/s before packet headers, so a wired network carries dozens.
- **16 bits** are fine for monitoring and playing along, but below what GNUbase records and mixes with. A main mix (the manual's first example) belongs on point 6 or on exported files.
- **The clocks differ.** Two interfaces that are 50 ppm apart drift 3 ms in a minute, so a source has to be resampled to follow the buffers' beat times.

## Limits that follow from GNUbase's rules

- **Deterministic rendering** (rule 6 in CLAUDE.md): what another computer sends is live input, as an audio interface's. It can be monitored and recorded. An offline export plays only what was recorded; a real-time export could take the live signal.
- **Real-time safety** (rule 5): network threads never meet the audio thread except through lock-free queues. A late buffer is silence and counts as a dropout.
- **Anticipative processing:** a received channel is a live source, so the tracks it plays through aren't prefetched ([anticipative-processing.md](anticipative-processing.md)).
- **Security:** nothing is announced or received until the user switches it on. Received sizes, rates and names are checked as any input from outside.

## If it is built

Each step is useful alone:

1. **Send:** an output bus or a channel has a "Send to network" switch that announces it as a Link Audio channel, with `link.audio.*` commands and the list of channels in the session. Beat times come from the phase that Link's part of #1853 reads.
2. **Receive:** the session's channels are input ports of the audio connections, so input busses, monitoring and recording work as with a device. A buffer per source evens out the network, with a setting for its length, which counts as the input's latency.
3. **Drift:** the resampler follows the beat times, checked with two clocks 200 ppm apart as the Link tests are.
4. **UI:** a page in the studio setup with the channels, their computers and dropouts.

Plugins on another computer, as part of a channel here, would be something else: the plugin hosts' protocol ([plugin-api.md](plugin-api.md)) over a network instead of shared memory, with a fixed latency that delay compensation evens out. No ticket asks for it, and freezing tracks and prefetching cover most of the need, so it isn't planned.

## Open until measured

Link Audio's latency and dropouts on a wired and a wireless network, and how well two GNUbase computers stay aligned with it. Link's own test plan asks for less than 3 ms between applications. Step 1 should measure both before the others start.
