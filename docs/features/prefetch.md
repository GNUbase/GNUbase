# Anticipative processing: insert chains, levels and prefetch links

[Anticipative processing](../anticipative-processing.md) (#192, #1866, reference manual pp. 1591-1592) computes what
nothing live reaches ahead of the audio device. The audio engine does it for the source nodes and inserts of audio and
instrument tracks, in real time and on threads of its own. The processing graph can also run any part of itself ahead
in larger blocks, which nothing in the engine uses yet ([Prefetch links](#prefetch-links)).

## Insert chains

- **The setting.** `audio.prefetch` (`settings.set`; in Studio Setup, Audio System, Anticipative Processing) is `off`,
  the default, or a level: `low`, `normal`, `high` or `extra`, which run 2, 4, 8 or 16 blocks of 512 frames at 48 kHz
  ahead, scaled with the sample rate and at least two of the device's blocks. Extra (#1866) is for big projects with
  many heavy plugins. `audio.get` has them in `prefetch`: the `level`, its `latency` in frames, the `latencies` of all
  levels, on how many channels and busses `channels` run ahead, and the `dropouts`.
- **What runs ahead.** A chain holds the nodes from what plays on a channel or output bus through its pre-fader
  inserts, strip and fader, and on a channel its sends, cue sends and side-chain sends. On an audio track these are its
  events, automation and pre section; on an instrument track its instrument, sequencer and MIDI parts; on a group or
  effect channel its inputs' output; on an output bus its source, inserts, fader and output node. A channel's post-fader
  inserts, a split insert, modulators, a side-chain input, an external effect or instrument, an open insert editor,
  automated sends or direct routes, automation in a write mode, a render tap, a drum sound with a MIDI output port, a
  decoder that head tracking turns or a lane can turn it on, or the MIDI click while it plays to a MIDI output port
  keeps it in the device's block, and so do a bus with automated direct routes, automation in a write mode, an external
  effect or an open editor, and an input bus. A group or effect channel and an output bus run ahead only when every node
  that plays into them runs ahead too: one that sums a monitored track stays in the device's block while the other
  tracks feeding it run ahead. A channel or bus without inserts runs ahead when it feeds one that does, and the
  metronome runs ahead when it plays into an output bus that does. Post-fader inserts run ahead on an output bus, but
  not on a channel. So a track stays in the device's block while it monitors or is record-enabled; an instrument track
  receives live MIDI (MIDI thru, a MIDI port or the chord pads), a MIDI track, MIDI send or drum sound plays into it, it
  plays a further output of another instrument, is a layer, or routes a further output to a return; an audio track has a
  channel or an output bus playing into it, with which its clips are lined up; or while meters measure the input
  (`meter.position`). A PFL listen node or an event connection out of a chain keeps its channel in the device's block
  too. Automation in a write mode keeps a channel or bus that writes in the device's block, so moves that a plugin makes
  itself while its editor is closed are recorded where they happen. Fader, send and strip changes are heard as late as
  the chain is ahead, and its fader's automation events, also those of a moved fader or the mute button, travel with the
  audio. A chain's meters, its gain reduction and its MIDI activity are measured with the block and published when its
  frames play, so they show what is heard as the others do; a chain that restarts starts its meters' windows over.
  `midi.inject`'s notes, MIDI thru and the keys and pedals MIDI thru holds reach a sequencer through a lock-free queue
  that the thread processing its block empties at the start, after clearing its input; an injected note into a track
  that runs ahead is heard as late as the chain is ahead while playback runs, on time while it stands, and the keys and
  pedals MIDI thru holds are released when a monitored or record-enabled track starts running ahead. What its instrument
  played travels with the audio for `midi.capture`, at the frames where it is heard.
- **`graph.get`.** For every node it reports `live`, whether the node runs in the device's block rather than ahead,
  and `reason`, why it stays live (`null` while it runs ahead): `prefetchOff` or `inputMeter` when the setting is off or
  meters measure the input, `inputBus`, `monitor`, `recordEnable`, `midiThru`, `midiPort`, `chordPads`, `headTracking`,
  `input`, `modulator`, `automatedSend`, `automatedDirectRoute`, `automationWrite`, `postFaderInsert`, `splitInsert`,
  `renderTap`, `externalEffect`, `externalInstrument`, `editorOpen`, `sideChainInput`, `midiRouted`, `instrumentOutput`,
  `layer`, `listen`, `midiOutputPort`, `downstream`, `noWork`, and `notSupportedYet`. It reports what the engine decided
  for its own graph, including the nodes of what fades out, the MIDI click, the listen mode and the processors attached.
  `pluginSwitchOff` and `jump` are reserved for the per-plugin switch and jump handling.
- **The same blocks.** Chains run in blocks of the device's own size, along the transport as it goes on from the
  current block (`Transport::steadyFrames`). So a plugin gets exactly the blocks it would get without prefetching, and
  the output is bit-identical, whatever the level, the number of threads and how far they got. Changes of a parameter
  or an edit are heard as much later as the chain is ahead.
- **Whatever isn't there is processed in the block.** `CompiledGraph::process` plays a chain's frames from its ring
  (`PrefetchChain`) if they are there. If not, it processes the chain in the block, on the audio thread and its
  workers, as without prefetching, and the threads run ahead again from there. So playback starts at once, without
  waiting for a lead, and a start costs what it costs without prefetching. Nothing runs ahead while playback stands, in
  arranger mode, or while external sync or Ableton Link may move it. A cycle jump, a punch and a planned stop end what
  can run ahead: the lead shrinks towards them and grows again after them.
- **A stop or a locate** applies at once (`PrefetchStream::begin` finds that playback isn't where the chains expected
  it, also while none is ahead, as a thread may just be processing the next block along the old timeline): what ran
  ahead fades out over 5 ms, or a block if that is shorter, into what plays now. The inserts can't take back what they
  have processed, so the tail of a reverb goes on from up to the latency later. A MIDI reset, a stop with Reset on
  Stop, and a stop's or locate's controller reset apply to a chain when it restarts in the device's block and is
  claimed there, not in a prefetch block along the old timeline that is thrown away: its sequencer, instrument and
  automation reset in that block.
- **Going live.** A track that starts monitoring gets a new graph at once. Its chain first plays out what ran ahead,
  then goes on in the device's blocks from exactly there: nothing is lost or played twice, and the input is heard
  after at most the latency. Input that comes while it plays out its ring waits in the sequencer's queue and plays in
  its first block in the device's block. Input that waits while the ring plays out is recorded where it is taken, so
  up to the latency late. The same happens as the setting goes off or the last insert goes, for which the track keeps
  its source node (`graph::describe`'s `sources`) until a graph after that.
- **Waiting.** When a thread is processing exactly the frames a block needs, the block waits for it: it takes no
  longer than processing them itself would. After half the block's duration it gives up and plays silence for the
  chain, counted in `dropouts`, and the chain starts again where playback is. A prefetch thread processes a chain's
  block only once the chains it reads have processed those frames.
- **Threads.** `PrefetchThreads` are as many as process the graph (`audio.setProcessing`), with real-time priority
  below theirs: the "Audio" task on Windows, the user-interactive quality of service on macOS, SCHED_FIFO's lowest
  priority on Linux. Each takes the chain that is furthest behind. They follow the real-time rules and sleep between
  the device's blocks; the audio thread wakes them after each. What they do isn't in the load that `audio.performance`
  measures for the device's block; it has theirs in `prefetchLoad` ([performance.md](performance.md)).
- **New graphs, voices and timelines** (`PrefetchStream`). While the threads have a graph, the audio thread keeps it
  between the blocks. It takes a new program, the disk streams' new voices, or a new timeline only at a moment when no
  thread is at work: it asks them to pause, plays on with what it has, and tries again in the next block. It never
  waits for that. A timeline is for one epoch: after a stop or a locate, a thread that was already past the check for
  the pause finds the old one and leaves the chain alone. The rings belong to the engine, so a new graph goes on with
  what ran ahead. Each chain's outputs have rings of their own, and a chain that reads another chain's output waits
  until that chain has processed those frames. A new level needs no graph: the rings have room for the highest one.
- **Disk streams.** A chain only runs ahead where its track's voices are ready (`Processor::readyAhead`), and stops
  before an event whose voice isn't there yet, as just after a start or a locate. It goes on once the voice is there,
  or in the device's block, so it needs its voices no sooner than without prefetching. The cue thread cues each such
  track from where its chain has got to (`Playback::setReadAhead`, `PrefetchStream::readTo`), the others from the
  cursor. That is where the chain's last finished block ended, and the block it is processing has read on from there
  already, so a voice that is a block further stays where it is too, however long the block takes. Each event keeps
  one voice that way, the one read last: the voices of earlier events that play the same part of the clip are free.
- **Offline.** `audio.render`, exports and previews process chains in the blocks: how far ahead of a stop a thread got
  must not show in a file.
- **Tests.** `tests/prefetchchains_tests.cpp` drives the graph's side and the threads against the same graph without
  chains; `tests/prefetching_tests.cpp` compares a project's output with and without the setting, for audio and
  instrument tracks, groups, effect channels, output busses and their live inputs, and plays edits, level changes, a
  track that goes live, a group with an insert that goes live reading the other track, a send that moves to another
  effect channel, two side-chain sends of one track into one input across graphs, a locate and a stop on a running
  device, including MIDI injection while playing and stopped, a key held through MIDI thru as the track starts running
  ahead, a short key press while a track that just went live plays out its ring, a sustain pedal at a stop and a locate,
  MIDI inserts above the divider, `midi.capture` with and without prefetching, and checks which chains run ahead and
  that a channel whose decoder follows the head and a track playing an external instrument stay in the device's block
  (`Engine::waitForPrefetch` makes blocks wait as long as it takes, so that the tests don't depend on the machine's
  load), and that the meters of a track and its group show the same levels, gain reduction and maxima as without
  prefetching at the same played position, that switching a write mode on and off while playback runs leaves the output
  bit-identical with 1, 2 and 4 threads, that a plugin's own change while a write mode is on is recorded at the same
  position with and without prefetching, and that `audio.performance` has the load of the threads while they work and
  none without them; `tests/midioutput_tests.cpp` checks that the MIDI click to a port and an instrument track's drum
  sound on a port stay in the device's block; `tests/midi_tests.cpp` queues input of two device blocks into one
  processed block. `graph.get` reports which nodes run in the device's block and why a project's audio track, instrument
  track, group, effect channel and output bus do or stay there, that automation in a write mode keeps a channel or bus
  live, that a PFL listen node keeps its channel live with the bus after it downstream, and that the MIDI click keeps
  the output bus it plays into live, and its channels and busses that run ahead agree with `audio.get`'s
  `prefetch.channels`. The `[benchmark]` test plays an insert that stalls for longer than High's lead: Extra has fewer
  dropouts.

## Prefetch links

Step 1 of the design note, for nodes of any kind in blocks longer than the device's, offline on one thread. It is
apart from the insert chains above, and nothing in the engine turns it on.

- **Live and prefetched nodes.** `NodeDesc::live` says a node must run in the device's block. With a
  `GraphDesc::prefetch` setup, every node that is not live, and that no live node sends to by audio, side-chain or
  events, is prefetched. Whatever receives from a live node is live too, so the closure is the design note's rule.
  Without a setup every node is live, and the graph processes as before.
- **Two schedules.** `CompiledGraph::process` runs the live nodes only, on the audio thread and the workers of #212,
  which count only their live senders; `width()` measures only those live nodes. `CompiledGraph::prefetch(transport)`
  runs the prefetched nodes for one block of the setup's `block` frames at the transport it is given, for the stream
  frames after the last block. The caller supplies a transport that is right for those frames, and keeps the lead at
  `prefetchLatency()`: an offline render fills the links, then alternates one device block with the prefetch blocks
  that keep them full.
- **Links.** Every prefetched node that a live node receives from, and every one marked `NodeDesc::linked` (an output
  bus the audio thread reads after `process`), has a link: a ring of `block * (blocks + 1)` frames, with `blocks` as
  `prefetchLatency()` has it, per audio channel, and for event connections a ring of events stamped with their stream
  frames. They are allocated when the graph is compiled. `process` copies its block's frames from the links into the
  nodes' buffers and events, so the live nodes, the delay compensation (#71) and the engine read them as if the node
  had run in that block. The output is bit-identical to the same graph without prefetching, whatever the device block
  (tested at 8 to 128 frames with stateful and position-driven sources, a prefetched chain, events across a link and
  a live source).
- **Block sizes and lead.** The prefetch block is the setup's, however short the device's blocks are: the nodes'
  buffers and the processors are sized and prepared for the longer of the device's block (`maxFrames`) and the
  prefetch block, as the design note's max(*B*, *P*) says, while `process` still takes at most `maxFrames` frames.
  So `prefetchBlock()` is `block` and `prefetchLatency()` is the setup's `latency()`, at 64-frame device blocks too.
  A setup whose latency is shorter than `maxFrames` gets blocks until it covers one (`prefetchLatency()` is then the
  next whole number of blocks at or above `maxFrames`): with less lead, `process` would find the links short of its
  frames in every block and play silence.
- **Dropouts.** A link that holds fewer frames than the block plays silence, and `prefetchDropouts()` counts the
  block. Events that reach the link after their frame played (a dropout) play at the start of the next block instead
  of getting lost; in a full event buffer an event that ends notes takes the place of the last one that doesn't, so
  a note-off still arrives. A prefetch block that finds the rings full does nothing and returns false.
- **System exclusive messages** (#2829). Their bytes belong to the block that made them, so an event link has a ring
  of bytes of its own (`SysexRing`), allocated with it, and the event points into that. A message's bytes are always
  contiguous: one that starts near the ring's end runs on into spare room behind it. The live side frees the bytes a
  block played at its next `process` (or `flushPrefetch`), so they stay valid for the whole block, also while
  `prefetch` fills the link. A link takes messages of up to 64 KiB (`g_maxLinkedSysex`, what a plugin takes in a
  block too) and has room for 64 KiB per prefetch block, for the blocks it holds and those the last device block
  came from, plus the spare room: at the extra level about 1.2 MB with device blocks up to one prefetch block, more
  with longer ones (about 2.2 MB at 8192 frames at 48 kHz). A new graph's links start empty, like the rest of them.
- **Lost events.** `prefetchLostEvents()` counts the events that `prefetch` drops: messages that are longer than
  64 KiB or find no room for their bytes, and events of any type that find the link's event ring full, which takes
  dropouts that let events pile up. The events after them still arrive. It doesn't count what a receiving node's
  input drops because more events reach it in one block than its buffer takes, as late ones can.
- **Flushing.** `flushPrefetch()` starts the links at the frames that play next, for a locate; the caller fills them
  again.
- **Levels.** `prefetchFor(level, sampleRate)` gives the block and the number of blocks: 2, 4, 8 and 16 blocks of 512
  frames at 48 kHz, scaled with the sample rate, for Low, Normal, High and Extra, with the latency in
  `PrefetchDesc::latency()`. The insert chains use the latency.
- **Real-time rules.** `process`, `prefetch` and `flushPrefetch` neither allocate nor lock. Both sides share the
  nodes' buffers, so they run on one thread for now; a prefetch thread of its own needs buffers of its own first
  (step 2).
