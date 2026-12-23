# Prefetch links and levels

Step 1 of [anticipative processing](../anticipative-processing.md) (#192, #1866): the processing graph can run part of
itself ahead of the device. Nothing in the engine turns it on yet: the audio engine describes every node as live,
which is today's behavior. The setting, the prefetch threads and the transport handshake are the next steps.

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
  frames at 48 kHz, scaled with the sample rate, for Low, Normal, High and Extra. Extra (#1866) is for big projects
  with many heavy plugins: twice High, with the latency it adds in `PrefetchDesc::latency()`.
- **Real-time rules.** `process`, `prefetch` and `flushPrefetch` neither allocate nor lock. Both sides share the
  nodes' buffers, so they run on one thread for now; a prefetch thread of its own needs buffers of its own first
  (step 2).
