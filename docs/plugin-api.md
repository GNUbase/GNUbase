# GNUbase plugin API

Design note for #61. Status: proposed; the header draft is in `src/plugin/` and a test adapts a built-in processor through it (`tests/plugin_api_tests.cpp`). It covers what the reference manual expects from plugins: insert and instrument slots (pp. 542–546, 981–997), the editor and its header (pp. 563–566), presets (pp. 567–571, 989–990), delay compensation (pp. 543, 994), side-chains (pp. 558–561, 996–997), remote controls (p. 1089), modulators (pp. 1049–1077) and per-note expressions (pp. 1293–1300).

## Goal

GNUbase hosts CLAP, VST3, AU, LV2 and FST plugins, and its own built-in plugins. Rule 4 of [CLAUDE.md](../CLAUDE.md) says every format is adapted to one internal API, so the engine has one code path for all of them, and features that no single format has can be added once. This note defines that API, the **plugin wrapper**:

- a small core interface: create, activate, process, look up extensions;
- extensions for everything else: ports, parameters, state, latency, tail, editors, presets, menus, and GNUbase's own;
- how each format maps onto it, and how it is split between the engine and the plugin host process (rule 3), so the IPC of #62 and the host process of #64 carry it.

## Where the API sits

```mermaid
flowchart LR
  subgraph app["gnubase"]
    Node["Plugin slot node<br>(graph::Processor)"]
    Builtin["Built-in plugin<br>(plugin::Plugin)"]
    Proxy["Remote plugin proxy<br>(plugin::Plugin)"]
  end
  subgraph host["gnubase-pluginhost"]
    Stub["Plugin stub"]
    Adapter["Format adapter<br>(plugin::Plugin)"]
    Plugin["CLAP, VST3, AU, LV2 or FST plugin"]
  end
  Node --> Builtin
  Node --> Proxy
  Proxy <-->|"control connection per host process,<br>audio connection per active instance"| Stub
  Stub --> Adapter --> Plugin
```

- A **format adapter** in the host process implements `plugin::Plugin` on top of one format. It is the only code that talks to a format.
- The **stub** in the host process drives an adapter from IPC messages, and the **proxy** in the engine implements `plugin::Plugin` by sending them. Proxy and stub are generic: they know the API, not the formats.
- **Built-in plugins** (#114) implement `plugin::Plugin` directly and run in the engine.
- The engine's **plugin slot node** is a `graph::Processor` that hosts any `plugin::Plugin`, local or remote. The graph doesn't know the difference.

`graph::Processor` stays the interface of the graph's own nodes (busses, channels, the channel strip). `plugin::Plugin` is for what sits in a plugin slot: insert effects, instruments and MIDI effects, built-in or third-party.

The API is the header-only module `src/plugin` (CMake target `gnubase-plugin`), without dependencies, so the engine, the host process and the adapters all include it. The proxy and stub go into `src/plugin/remote`, which adds the dependency on `ipc`.

## Core interface

`src/plugin/plugin.h`, modeled on CLAP's `clap_plugin` and `clap_host`:

| Type | Role |
|---|---|
| `Descriptor` | id (`<format>:<format id>`), format, the format's own id, name, vendor, version, CLAP's feature names (`instrument`, `audio-effect`, `note-effect`, `analyzer`, ...). DAWproject's plugin elements need the format and its id separately. After `init`, an instance's descriptor also says whether the plugin supports 64-bit float processing (`doublePrecision`: `canProcessSampleSize(kSample64)`, or CLAP's `CLAP_AUDIO_PORT_SUPPORTS_64BITS` on every audio port), for information. |
| `Factory` | lists the descriptors of one plugin file (or of the built-ins) and creates instances. The scanner (#66) uses it. |
| `Plugin` | an instance: `init`, `setProcessMode`, `activate(sampleRate, minFrames, maxFrames)`, `deactivate`, `startProcessing`, `stopProcessing`, `reset`, `process`, `extension(id)`, `onMainThread`. |
| `Host` | what the plugin may ask: `requestRestart`, `requestProcess`, `requestCallback`, `extension(id)`. |
| `Process` | one block: frames, steady time, process mode (for information), audio buffers per port, input and output events, transport segments. |
| `CheckedPlugin` | a `Plugin` that checks every call against the thread tags and the lifecycle, for debug builds (`src/plugin/checkedplugin.h`, see "Threading rules"). |

The lifecycle is CLAP's, with the same states for every format:

```mermaid
stateDiagram-v2
  [*] --> Created
  Created --> Inactive: init
  Inactive --> Active: activate
  Active --> Processing: startProcessing
  Processing --> Active: stopProcessing
  Active --> Inactive: deactivate
  Inactive --> [*]: destroy
```

- After `init` the plugin's audio ports, note ports and parameters are known, so an inactive plugin already has its automation lanes and generic editor, and configurable ports are set up before the first activation. They change only when the plugin asks for a rescan (`HostAudioPorts`, `HostNotePorts`, `HostParams`).
- `setProcessMode` is called while the plugin is inactive, and the mode holds until the next call; see "Process" below.
- `activate` allocates; the block size is between `minFrames` and `maxFrames`. A slot is activated with the larger of the device block size and the prefetch block size, so moving between the live and the prefetch path never reactivates it ([anticipative-processing.md](anticipative-processing.md)).
- `process` returns a status, as in CLAP: `Error` (the host outputs silence and reports the plugin), `Continue`, `ContinueIfNotQuiet`, `Tail` or `Sleep`. With the constant masks on the audio buffers, this is how GNUbase stops processing plugins on silent passages (reference manual p. 543) for every format, not only those that support it themselves: a sleeping plugin is skipped until it gets events or input that is not silent.
- `reset` forgets the past (delay lines, voices) without reallocating; the transport uses it on locate.
- Methods report failure by their result. An exception that escapes a plugin is caught by the stub, and the plugin is reported as failed (#65).

### Process

- **Audio:** one `AudioBuffer` per port, 32-bit float, with a `constantMask` per channel (silence and other constant signals) in both directions. Inputs and outputs never share memory: the IPC path has separate buffers anyway, and several formats don't allow processing in place.
- **Steady time:** the stream frame of the block's first frame, which counts on while the device runs. Prefetch blocks lie on a fixed grid of stream frames, so a plugin can tell where it is even when blocks are larger than the device's.
- **Process mode:** `Realtime`, `Prefetch` or `Offline`. Every format sets it outside processing: CLAP's render mode on the main thread, VST3 in `setupProcessing`, AU with its offline render property while uninitialized. So the mode is a main-thread call, `setProcessMode`, while the plugin is inactive, and changing it on an active plugin is a restart: the engine deactivates the plugin, sets the mode and activates it again at a block boundary, as for a latency change. `Process::mode` tells each block what it is, for information only.
  - An export or `audio.render` sets `Offline` before it starts and restores the mode afterwards; the watchdog (#65) gives offline blocks a relaxed deadline (seconds instead of a fraction of the device block), since a plugin may render slower than real time.
  - A slot that moves from the prefetch to the live path during playback ([anticipative-processing.md](anticipative-processing.md#moving-a-node-between-the-paths)) gets `Realtime` blocks at once, but keeps its `Prefetch` mode until the next stop, when the engine restarts it with the new mode. Moving never waits for a restart.
- **Transport:** `TransportSegment`s, the first one at offset 0. A new segment starts where cycle playback jumps, recording punches in or out, and at each point of the project's tempo map, so cycle jumps and tempo changes are sample-accurate for plugins as they are for the engine (#16). Each segment has the tempo at its first frame (`plugins::convertTransport`); under a ramp the tempo changes within a segment, and the built-in plugins read the project's tempo map for that (`processors::HostTempoMap`). A block has up to 64 segments (`plugins::g_maxTransportSegments`), as a host process takes them. `Transport` is a fixed 64-byte record: flags (playing, recording, cycle, tempo and musical positions valid), position in samples and quarter notes, tempo, bar start, bar number, time signature, cycle start and end.
- **Events:** `EventList`s in and out, see below.

## Extension mechanism

Everything beyond the core is an **extension**, as in CLAP:

- An extension is a C++ interface with a static `extensionId()`: `"gnubase.params"`, `"gnubase.gui"`. The id names one version of the extension; an incompatible change gets a new id (`"gnubase.params.2"`), and a plugin can offer both while hosts move over.
- `Plugin::extension(id)` and `Host::extension(id)` return a pointer or `nullptr`. `extension<Params>(plugin)` is the typed lookup; `provide<Params, State, ...>(this, id)` answers lookups in an implementation and casts to the right base class first, so multiple inheritance can't return a wrong address.
- Hosts look extensions up once, on the main thread after `init`, and keep the pointers for the instance's lifetime. Nothing is looked up while processing.
- One class usually implements several extensions, so every method name is unique across all extensions (`audioPortCount`, `paramCount`, `saveState`, `guiShow`). Two extensions can never force one implementation on each other.
- Extensions are C++ interfaces, not a C ABI. Adapters, built-ins and the engine are all GNUbase code built with one compiler; the stable boundary to the outside world is each plugin format, and across processes it is the IPC protocol, not the C++ layout.
- Every extension the API defines also needs its proxy and stub. A test checks that the proxy implements every
  extension id listed in the API, like the check that every command has its MCP tool and Lua function (#31). The proxy
  only answers `extension(id)` for the ids the remote adapter reported when it was initialized; `Timers` and
  `FileDescriptors` are served inside the host process and never cross to the engine.

The extensions of the draft (`src/plugin/extensions.h`):

| Extension | Side | What |
|---|---|---|
| `AudioPorts` | plugin | audio input and output ports: id, name, channels, layout (mono, stereo, surround with a speaker mask, ambisonic), main or side-chain, optional |
| `ConfigurableAudioPorts` | plugin | the host asks for layouts, e.g. a surround bus |
| `AudioPortsActivation` | plugin | turns ports on and off: side-chain inputs and the outputs of multi-output instruments (pp. 564, 987); while inactive, and on the audio thread for plugins that can |
| `HostAudioPorts` | host | the ports changed |
| `NotePorts`, `HostNotePorts` | both | note input and output ports and the dialects they take: notes, MIDI 1.0, MPE, MIDI 2.0; the ports changed |
| `Params`, `HostParams` | both | parameters, see below |
| `State`, `HostState` | both | saving and loading; the host learns about changes parameters don't show |
| `Presets` | plugin | the plugin's programs and preset files, and loading one |
| `Latency`, `HostLatency` | both | the plugin's latency and its changes |
| `Tail`, `HostTail` | both | how long the plugin sounds after its input went quiet, and its changes |
| `Render` | plugin | the plugin depends on real time, so offline and prefetch blocks must come in real time |
| `NoteNames`, `HostNoteNames` | both | names of keys, e.g. a drum kit; an instrument's are its sounds in the drum editor (p. 1234); the names changed |
| `KeySwitches` | plugin | GNUbase extension, see "GNUbase extensions" |
| `NoteExpressions` | plugin | the per-note expressions the plugin plays on a note port's channel, common ones and its own, with their names, units, ranges, defaults, steps and flags (bipolar, one-shot, absolute) |
| `Voices`, `HostVoices` | both | how many voices the plugin plays and can play, for per-note modulators (pp. 1049–1077); its changes |
| `Gui`, `HostGui` | both | the editor, see below; key presses the editor didn't handle go to GNUbase's key commands, `HostGui::guiFrameMoved` reports a move or resize of the editor's frame, and `HostGui::guiFramePressed` a press in the frame or its view, which closes the menus of GNUbase's editor header |
| `GuiFrame` | plugin process | the editor's frame window: Allow Window to be Resized (p. 565) and the frame's outer rectangle on the desktop, for GNUbase's editor header |
| `Timers`, `HostTimers` | both | periodic timers, fired on the main thread; the host process serves them |
| `FileDescriptors`, `HostFileDescriptors` | both | POSIX file descriptor watches, level-triggered on the main thread; the host process serves them |
| `RemoteControls` | plugin | pages of eight parameters for hardware controllers and the editor's remote controls (p. 1089) |
| `ContextMenu` | plugin | the plugin's own entries for GNUbase's menus |
| `HostContextMenu` | host | GNUbase's parameter menu (automation, remote controls) for a knob the user right-clicks in the editor |
| `HostMenuPopup`, `MenuPopup` | both | GNUbase's popup with the plugin's own entries below GNUbase's; the plugin hears when it closes and which of its entries was chosen |
| `ThreadCheck` | host | which thread the plugin is on |
| `HostTrackInfo`, `TrackInfoListener` | both | the channel's name, color and channel count; the plugin hears when they change |
| `LowLatency` | plugin | GNUbase extension, see "GNUbase extensions" |

## Threading rules

Every method in the headers is tagged with the thread it may be called on:

- **[main]**: the instance's main thread. In the host process it is the thread that runs the OS event loop, which is what CLAP's main thread, the VST3 UI thread, AU's main thread and LV2's UI thread all expect. For a built-in plugin it is the engine's command thread. For a remote plugin, the engine side's main-thread calls come from the host manager's **job thread** (slow calls) and the command thread (quick queries), never at once for one instance; what the plugin asks of the engine arrives on the **plugin control thread** of its host process connection (below).
- **[audio]**: the thread that processes the instance: the audio thread, a worker (#212) or a prefetch thread (#23). It can change from block to block, but only one thread processes an instance at a time, as for every `graph::Processor`. Real-time rules apply (rule 5).
- **[any]**: any thread, real-time safe.
- A state after the thread, as in **[main, inactive]** or **[main, active]**, says when in the lifecycle a call is allowed.

Further rules:

- `Params::flushParams` is called on the audio thread while the plugin processes and on the main thread while it doesn't, never both at once. That is GNUbase's rule; CLAP's is by activation (audio thread while active), so the CLAP adapter tells its plugin that a flush of an active plugin is an audio-thread call, wherever it runs. A remote plugin is the exception: while it processes, its flush runs on the main thread instead, waits for its host process and must not be called on an audio thread.
- A plugin's own threads are its business, but everything it calls on its host follows the tags. The adapters check this with `ThreadCheck` in debug builds.
- The tags are checked, not only documented: in debug builds the engine wraps every plugin of a slot, and the stub every adapter, in a `CheckedPlugin` (`src/plugin/checkedplugin.h`). It asks the host's `ThreadCheck` which thread a call is on and keeps the lifecycle state, and it reports every call on the wrong thread or in the wrong state (`activate` before `init`, `process` while not processing, `setProcessMode` while active, destroying an active plugin) through a real-time safe handler, which the engine points at `GNUBASE_ASSERT`. A reported call isn't passed on: it fails with `false`, `ProcessStatus::Error` or `nullptr`. Its wrappers cover every extension the proxy and stub carry, so their thread and lifecycle rules are checked in tests too.
- In the host process, the stub serializes main-thread calls on the main thread and runs `process` on a real-time thread that waits for IPC requests (#64). Timers, file descriptor watches (CLAP, VST3's run loop on Linux), LV2's worker and FST's editor idle calls are served by the host process itself and never cross to the engine.
- On the engine side, the command thread never waits for a host process for long. Main-thread calls to remote plugins go through the host process's control connection, which one **plugin control thread** per host process serves (see "Split across the engine and the host process"). Quick queries (value texts, flushing parameters while inactive, the process mode) have a short timeout (`Deadlines::query`, 2 s); slow operations (starting a host process, creating, activating and moving an instance, loading state or a preset, fetching what a notification changed, opening an editor) run as jobs on the host manager's job thread (`HostManager::load`, `run`, `setMode`), with a long timeout (`Deadlines::job`, 30 s), and the engine reports their completion as an event. A reply that comes after its timeout is dropped; a late create is undone with a destroy, a late activate with a deactivate. A block its host doesn't answer in time is silence for that plugin and block; a plugin that answers no block in time for 250 ms hangs, and so does its host process (#65 recovers them).

## Audio ports and side-chains

- Every format's buses become ports. The **main** input and output carry the channel's signal; other inputs are **side-chain** inputs (pp. 558–561, 996), other outputs auxiliary outputs, e.g. of multi-output instruments.
- A port has an id, a name, a channel count and a layout. Surround layouts use the WAVE_FORMAT_EXTENSIBLE speaker mask; ambisonic ports use ACN order and SN3D normalization. Adapters convert from VST3 speaker arrangements, AU channel layouts and LV2 port groups.
- `ConfigurableAudioPorts` lets the engine ask for the layout of the channel a plugin is inserted in. A plugin that can't take it is inserted with its own layout, and the engine maps channels.
- `AudioPortsActivation` implements the reference's "activate outputs" and side-chain switches. `setAudioPortActive` is **[main, inactive]**: VST3's `activateBus` only works in the setup state, and CLAP allows it only while inactive. Inactive ports get a buffer without channels, which saves IPC bandwidth too; switching one of an active plugin is a restart, which creates a new audio connection with the new port-to-channel map.
- Plugins that can switch ports while processing (CLAP's `can_activate_while_processing`) say so with `audioPortsActivatableWhileProcessing`, and the engine then switches them on the audio thread with `setAudioPortActiveWhileProcessing` between two blocks, so a side-chain can be turned on during playback without a restart. Such a plugin's audio connection has room for all its ports: a port switched off keeps its channels in the block, and the engine passes silence with the constant mask set instead of copying. The message that switches it goes before the block on the audio path.

## Events and notes

`src/plugin/events.h`. An `Event` is a fixed 56-byte record without pointers (`static_assert`ed), with the frame offset in its block, a namespace and a type:

| Offset | Field | Type | |
|---|---|---|---|
| 0 | `offset` | uint32 | frame within the block |
| 4 | `space` | uint16 | the namespace of `type`; `g_coreEventSpace` (0) for `EventType` |
| 6 | `type` | uint8 | `EventType` in the core namespace |
| 7 | `reserved0` | uint8 | 0 |
| 8 | `flags` | uint16 | `Live`, `DontRecord`, `DrumSound` (notes whose key is a drum sound's pitch, which the built-in MIDI effects keep on the notes they play for them) |
| 10 | `port` | int16 | note port, -1 for any |
| 12 | `noteId` | int32 | -1 for any |
| 16 | `channel` | int16 | -1 for any |
| 18 | `key` | int16 | -1 for any |
| 20 | `param` | uint32 | parameter id |
| 24 | `value` | double | velocity, plain parameter value, modulation amount or expression value |
| 32 | `expression` | uint32 | expression id of a `NoteExpression` event |
| 36 | `output` | uint32 | internal MIDI effect routing; built-in effects keep the note's output index |
| 40 | `data` | uint32[4] | MIDI bytes, a universal MIDI packet, the sysex offset and size, or a `NoteOn`'s MIDI 2.0 note-on attribute in `data[0]` (bits 16-23 its type, bits 0-15 its data) |

- **Namespaces:** `space` makes the record extensible without changing its layout. Events of GNUbase's own extensions, such as articulations (#175), get a namespace of their own with its own types, a fixed id defined next to the extension. A receiver ignores events of namespaces it doesn't know, and the IPC passes every event on as it is, so a new namespace changes neither the record nor the protocol.
- **Notes:** `NoteOn`, `NoteOff`, `NoteChoke`, and `NoteEnd` as an output (a voice ended, so the host can free its
  per-voice modulation). Notes are matched by note id, port, channel and key, with -1 as a wildcard, as in CLAP.
  Velocities are 0 to 1. A `NoteOn` may carry a MIDI 2.0 note-on attribute (#1862), the orchestral articulation
  profile's classification (0x10-0x1F) and 16-bit data, packed into `data[0]` by `packNoteAttribute()`, and read with
  `noteAttributeType()` and `noteAttributeData()`.
- **MIDI 2.0 note-on attributes in the adapters (#1862):** the CLAP adapter sends a `NoteOn` with an attribute as a MIDI
  2.0 note-on packet when the plugin's note input port supports the MIDI 2.0 dialect. The VST3 adapter sends it as VST
  3's integer note expression `kMidi2NoteOnAttributeStart` plus the type, for the voice's note id. The engine keeps MIDI
  1.0 outputs on the map's key switches and controllers.
- **Per-note expressions:** `NoteExpression` events with a 32-bit expression id. Ids below `g_firstPluginExpression` (0x10000) are the common set of CLAP, VST3 and MPE (#176): volume, pan, tuning, vibrato, expression, brightness and pressure (`expressionId(NoteExpression::Pan)`), numbered as VST3 numbers its predefined types. Ids from `g_firstPluginExpression` on are the plugin's own, such as VST3's custom note expressions, which the plugin describes with names and ranges in `NoteExpressions` (#1516). In both directions, the adapters keep the common ones' values in their ranges and drop a value that isn't a finite number; the VST3 adapter also keeps the plugin's own ones, which are normalized, from 0 to 1. A plugin that says nothing about its expressions gets the common ones and ignores what it doesn't play.
- **MIDI 2.0's per-note messages in the adapters (#1516):** `expressionFromPacket()` in `src/pluginhost/noteconverter.h` reads a per-note pitch bend, over 48 semitones, and the registered per-note controllers 7, 10, 11, 74 and 77 as the expressions that `NoteConverter` sends them for. The VST3 adapter does so with the packets a plugin gets and gives it the other registered and the assignable per-note controllers as VST3's note expression types for them (202000 and 201000 plus the number), as integer events (`kNoteExpressionIntValueEvent`) with the packet's 32-bit value; the SDK defines neither the kind of event nor the scale for them, so both are our reading. In the wrapper these types are the plugin's own expressions with values from 0 to 1, also when a plugin sends such an event. The CLAP adapter does so with the packets a plugin sends. Without a sounding note on their key they reach no VST3 plugin, whose expressions need a note. The engine doesn't take part yet: `PluginSlot` sends hosted plugins MIDI 1.0 messages and expression events but no per-note packets, and passes on the notes they send but not their expressions.
- **Parameters:** `ParamValue`, `ParamMod`, and as outputs `ParamGestureBegin` and `ParamGestureEnd`.
- **MIDI:** `Midi` (MIDI 1.0 bytes), `Midi2` (one universal MIDI packet) and `Sysex` (the bytes are in the list's byte arena, the event holds offset and size).

An `EventList` is allocated once with a capacity for events and sysex bytes, and only accepts events in order of their offsets. The proxy copies lists into the IPC rings as they are, and the stub copies them out again into lists of the same capacity, so the same records work in the engine, in shared memory and in the host process, between 32- and 64-bit processes (#62).

A full list never loses events silently:

- `push` counts every event it refuses (`dropped()`, until the list is cleared). The plugin slot, and a track's sequencer for its MIDI effects, log the counts of their input and output lists through the real-time logger in the first block that drops events, and not again until a block drops none, and the host process reports the output events it couldn't pass on in the block's result (see "The plugin block record").
- The last places of a list (`endReserve()`, an eighth of the capacity by default) only take events that end something: `NoteOff`, `NoteChoke`, `NoteEnd` and `ParamGestureEnd`. A list that fills up with notes or parameter changes still takes the ends of what it already holds, so a lost gesture end can't leave touch automation recording and a lost note off can't leave a note hanging.

Dialects: the engine always produces notes and expressions; it builds no MIDI for an instrument or an audio effect, only for a MIDI effect, see below. A note port says which dialects it takes, and the adapters convert where a plugin wants MIDI 1.0, MPE or MIDI 2.0, with one shared helper, `NoteConverter` in `src/pluginhost/noteconverter.h` (allocating MPE channels per voice, mapping expressions to pitch bend, channel pressure and CC 74; [clap-adapter.md](features/clap-adapter.md) has the table). MIDI that comes from a device and is meant for the plugin as MIDI (a MIDI-thru to a plugin that reads program changes, say) passes as `Midi` events. A MIDI effect's note port (feature `note-effect`) takes notes and MIDI 2.0, and the engine sends it the controllers, pitch bend, pressure and program changes of the events it changes as `Midi2` packets, so they pass through it at full resolution and come back as they were (#1380).

- **MIDI for a port that only takes notes** (no MIDI dialect): the engine doesn't send it there. It counts what it drops, and the routing UI can show that the port takes no MIDI. Channel-wide pitch bend and pressure can reach such a port as tuning and pressure expressions with a wildcard note id and key, which every note port takes (#176).
- **VST3** has no CC, pitch bend or channel pressure events: its event buses report the notes dialect and MIDI 1.0, input buses MIDI 2.0 too, and the adapter turns those MIDI messages into parameter changes through `IMidiMapping2`, or `IMidiMapping` where the controller lacks it; the first also assigns MIDI 2.0's registered and assignable controllers. It reads the mapping on the main thread after `init` and again when the plugin calls `restartComponent(kMidiCCAssignmentChanged)`, and publishes the table to the audio thread as an immutable snapshot, so processing never calls the edit controller. A converted message becomes a `ParamValue` for the processor, and also an output `ParamValue` event with `DontRecord`, so the engine's parameter mirror follows it without recording it as automation. Bank selects (CC 0 and 32) are controllers like any other. A program change sets the program change parameter (`kIsProgramChange`) of the unit that plays its bus and channel (`IUnitInfo::getUnitByBus`, else the root unit) to program / step count, as VST3 hosts do; the table is read with the MIDI mapping. A MIDI 2.0 program change with a valid bank sends the bank selects first. Poly pressure becomes `kPolyPressureEvent`, with the note id of the voice it touches, or with only the key when no voice plays it. System exclusive messages become `kDataEvent`s of type `kMidiSysEx`. MIDI the plugin has no use for (unmapped CCs, programs its list doesn't have) is dropped.

Formats without sample-accurate input for some events (LV2 control ports, FST parameters, mid-block transport changes in
VST3, AU and FST) are processed by the adapter in sub-blocks split at those events, with a shared helper that also
adjusts the transport and steady time of each sub-block. Their minimum sub-block is 32 frames
(`plugin::g_minParameterSubBlock`, a constant, not a setting), which bounds the overhead of frequent parameter changes
and keeps rendering bit-identical for any thread count. CLAP and VST3 keep sample-accurate events untouched. LV2 plugins
that demand fixed block sizes (`bufsz:fixedBlockLength`) are left out of the plugin list. FST plugins can't say so and
are always split.

## Parameters and automation

`Params` (plugin) and `HostParams` (host):

- A parameter has a **stable 32-bit id**, flags, a name, a module path for grouping (`"Oscillators/Osc 1"`), a unit for its values (e.g. `dB`; empty for plain numbers), a range, a default and, if it is stepped, a step count. Flags: stepped, periodic, hidden, read only (meters such as gain reduction), bypass, automatable (also per note), modulatable (also per note), enum, requires process, and file: the parameter is a file, whose **value is the 32-bit FNV-1a hash of its path** and whose text (`paramValueToText` and `paramTextToValue`) is the path, so a file is set through a command's text (`parameter.set`'s `text`) and so through MCP and Lua, which wrap the engine commands; a file parameter is listed like the others, so that parameter.set's text reaches it.
- **Values are plain values** in the parameter's range, as in CLAP and in GNUbase's built-in processors (dB, Hz). Formats with normalized values (VST3, FST) declare the range 0 to 1 for every parameter, stepped ones included, so the adapter never needs a non-real-time conversion while processing, and automation is stored in the format's own values (below). A stepped parameter's values are *minimum + k × (maximum − minimum) / stepCount*: a CLAP parameter from 0 to 4 has the step count 4, and so does a VST3 parameter with the step count 4, whose values are 0, 0.25, ... 1. A normalized value between two steps belongs to the step VST3 gives it, *min(stepCount, ⌊value × (stepCount + 1)⌋)*, so the VST3 adapter quantizes values, defaults and parsed texts by that rule. `paramValueToText` and `paramTextToValue` give the plugin's own texts on the main thread; for VST3 they call the edit controller.
- **Changes from the host** are `ParamValue` events at their offset: automation (#120), the generic editor, MCP and Lua (#75). While a slot is off, so that its plugin is inactive, the engine sends them with `flushParams` as a job on the plugin job thread. An active plugin whose device is stopped gets them with its next block.
- **Changes from the plugin** come back as output events from `process`: `ParamValue` for the value, `ParamGestureBegin` and `ParamGestureEnd` around a drag in the editor. Formats that report edits on the main thread (VST3's `beginEdit`, `performEdit`, `endEdit`, AU's parameter listeners, LV2 UIs' port writes) are turned into output events by the adapter, which calls `HostParams::requestParamFlush` when the plugin isn't processing; the engine then flushes an inactive plugin and takes the output events, which update the document but write no automation. For VST3 the adapter also passes the editor's changes on to the processor component, which a VST3 host has to do. Many VST3 plugins call the component handler from their audio thread; the adapter queues such calls (edits, restarts, the dirty flag) without blocking, asks for a main-thread callback and handles them there, as if the editor had made them. Its parameter queues for the processor are sized at activation for every parameter; changes that still don't fit wait for the next block, and a queue that is full takes a change at its last point. The other way, the controller learns the values the processor got or reported with the next main-thread callback, the latest one of each parameter, however many came.
- **Gestures** drive touch automation: between begin and end the automation of that parameter records instead of playing (#70, #120). Every gesture ends: the slot ends those a plugin leaves open when it is deactivated, destroyed or fails, keeps an end the engine's queue has no room for until the next block, and gets the parameter changes and gestures of a block its host process answered too late with the next block. Output events carry the stream frame of their block, so recorded automation lands at the frame the plugin processed when the change arrived. That is the frame the user hears only on the live path: a prefetched slot runs up to the prefetch latency ahead, so its knob moves would lag and its touch automation would land early. A slot whose editor is open, or whose automation is in a write mode, is therefore a live source ([anticipative-processing.md](anticipative-processing.md#two-paths-through-one-graph)). Today an open editor makes it one, a write mode doesn't yet ([features/prefetch.md](features/prefetch.md#insert-chains)).
- **Modulation** (the reference's modulators, pp. 1049–1077) uses `ParamMod` for parameters marked modulatable: an offset that doesn't change the value or the automation. For other parameters the engine sends `ParamValue` events computed from the automated value plus the modulation, and keeps the automated value as the base, so stopping modulation restores it.
- **Per-note values** (CLAP's polyphonic parameters) are `ParamValue` and `ParamMod` events with a note match.
- **Automation curves** are sampled by the engine at their breakpoints and in between at a fixed resolution. A linear
  segment goes to a plugin whose `Params::paramChangesInterpolated()` is true (VST3) as breakpoints: the segment's start
  and end with their sample offsets, which the plug-in interpolates linearly between. Other formats get sampled values;
  curved segments get a point every 32 frames (`g_minParameterSubBlock`).
- **The engine keeps a mirror** of every parameter value of a slot, updated from what it sends and from the plugin's
output events. The UI, MCP and Lua read values from the mirror without a round trip to the host process. Display texts
are fetched for parameters that are shown with `Params::paramValueToText`, and text input with
`Params::paramTextToValue`, on the command thread, with the generic number text as fallback. A failed slot's plugin
isn't asked, and after one query goes unanswered the rest of that command uses the generic texts for that plugin, so
a hung host stalls a command at most once.
- **In the document** (`src/engine`), a slot's plugin reports its parameters when the engine makes it: the job that
  activates it reads `Params` and the engine sends them to the command thread with `plugin.parameters`, which
  `document.h` keeps as transient `PluginParameter`s (not in the file or in undo). `parameter.list`, `parameter.get`,
  `parameter.set`, automation targets and the render snapshot then know the plugin's parameters, their names, module
  groups, ranges, steps and values, also for plugins that aren't built in. A parameter the plugin reported uses the
  plugin's own `Params::paramValueToText` and `paramTextToValue` for display texts and text input in those commands,
  with the generic number text as fallback; its `module` is the parameter's `group` in `automationLane.targets` when it
  has one. A re-posted list keeps a parameter's value, which the plugin's own reports update; a value a plugin reported
  isn't sent back to it. When a plugin calls `HostParams::rescanParams`, the engine reads its `Params` again on the main
  thread, updates the slot's mirror and re-posts the slot's list with `rescan` true: the plugin's names, modules, flags,
  ranges and values replace what the document had, as its own changes do, and aren't sent back to it; a re-posted list
  without `rescan` keeps the document's values. A rescan asked for while a preset or state load is pending waits until
  the load's job has run its finish command or failed, which brings the loaded parameters to the document or leaves the
  plugin instance unchanged, so it doesn't land before the load's undo step or wait forever. The change is transient,
  not in the file or in undo, and automation lanes of parameters the plugin no longer reports are kept. `plugin.insert`
  takes built-in effects and effects of other formats that the plugin scan knows (#66, #282).
- `HostParams::rescanParams` tells the engine what changed: values (after a preset), texts, infos, or everything (only
  while inactive, e.g. a plugin that changes its parameter set with its configuration). Values, text and info rescans
  are applied while the plugin is active when its parameter ids and their order stay the same: the slot re-reads its
  parameters, takes their values and doesn't send them back, and re-posts the list. A parameter list change (ids added,
  removed or reordered) is applied only while the plugin is inactive; a list change asked for while active is ignored
  until the plugin is made again, as the proxy ignores it in a host process. A rescan asked for from an audio thread is
  ignored.
- **Bypass:** the slot's bypass switch is the engine's for every format: a short crossfade to the input delayed by the plugin's latency, so bypassing never shifts timing. A plugin's own bypass (VST3 `kIsBypass`, AU's bypass property, LV2's `lv2:enabled`, CLAP's bypass flag) is a parameter with the bypass flag, which the switch doesn't touch.
- DAWproject automation refers to parameters by id and stores values in the parameter's own range. A VST3 plugin's range is 0 to 1 for every parameter, so its automation is stored normalized, as DAWproject expects (#72).
- **Ids** must stay the same across versions of a plugin, because automation and saved projects use them. CLAP, VST3 and AU have such ids. LV2 control port indices don't: a new version can insert ports. The LV2 adapter uses a 32-bit FNV-1a hash of the port's `lv2:symbol`, which LV2 requires to stay stable, and of a `patch:` property's URI for those (#3082). A collision within one plugin, unlikely as it is, is resolved in port order by taking the next free id, and the state stores symbols, not ids.

## State and presets

- `State::saveState` and `loadState` exchange the plugin's whole state as bytes, with a context: project, preset (no project-specific data such as sample paths) or duplicate (copying the plugin to another slot).
- **The state is the format's own preset file:** a `.vstpreset` for VST3 (it holds both the component and the
  controller state, or the parameter values in place of the component's if it has none), an `.aupreset` property list
  for AU, the plugin's state stream for CLAP, the Turtle of LV2's state interface, and for FST an `.fxb` with the chunk
  of all programs, or an `.fxp` for a preset (the current program's chunk) and for a plugin without chunks (the
  parameter values). A GNUbase user preset of a plugin is a file of the format too (#72).
- **In a DAWproject file** each slot is a device in `project.xml`: a `BuiltinDevice` for a built-in processor, and a
  `Vst3Plugin`, `ClapPlugin`, `AuPlugin` or `Vst2Plugin` for another format, whose `deviceID` is the plugin's id
  without the format prefix. The device's `State` element refers to the state bytes in the container under
  `plugins/`, with the format's own extension (`.vstpreset`, `.clap-preset`, `.aupreset`, `.fxb` or `.fxp`; `.state`
  for a built-in processor's blob). DAWproject requires plugin states to be embedded, so `project.save` always writes
  them as they are, and `project.load` reads them back when GNUbase's entry is missing or another application
  changed `project.xml`. A plugin this build doesn't have keeps its slot and its state, so saving the project
  again doesn't lose them (#72).
- `HostState::markStateDirty` reports changes that parameters don't show, such as a sample loaded in the editor.
- Host features built on state, without a plugin extension: A/B settings and copying between them, copy and paste of settings between instances of a plugin, the default preset of a plugin (pp. 564–570), and reloading a crashed plugin with its last state (#65): `RemotePlugin` keeps the bytes of the last state the engine knew of it (the one it was loaded with, or the one saved or moved, except one saved for a preset), and `pluginhost.reload` loads them into a fresh instance in a new host process ([features/plugin-recovery.md](features/plugin-recovery.md)).
- `Presets` lists a plugin's factory programs and the preset files in its format's folders, and loads one; next and previous preset (p. 563) step through the list. GNUbase's preset browser adds its own preset files and those of other formats' folders (#72), and its plugin preset commands also address hosted instrument slots by their channel's id (#73). Insert chain presets are lists of plugins with their states, handled by the engine as GNUbase FX chain preset files (#72).

## Latency and tail

- `Latency::latency()` is read on the main thread while the plugin is active; delay compensation (#71) uses it. A plugin that changes its latency calls `HostLatency::latencyChanged`, and `Host::requestRestart` if it is active. The engine then deactivates and activates it again at a block boundary, outputs its input delayed by the old latency meanwhile (or silence for an instrument), and compiles a graph with the new latency. Formats: CLAP latency changes need a restart; VST3 reports `kLatencyChanged`; AU a property change; LV2 a latency output port; FST `audioMasterIOChanged`.
- A latency is `g_maxPluginLatency` at most, 2^23 samples. A plugin that reports more is not activated ([features/plugin-hosting.md](features/plugin-hosting.md#what-a-host-process-may-report-3277)).
- The IPC round trip adds no latency: a slot's block is processed by its host process within the same cycle (#62). There is no asynchronous mode that hands blocks over one cycle late: the overhead stays within its budget without one (#76, [features/plugin-hosting.md](features/plugin-hosting.md#performance)).
- `LowLatency`, a GNUbase extension, lets a plugin drop look-ahead for live playing; see below.
- `Tail::tail()` says how long a plugin sounds after its input went quiet (`g_infiniteTail` for reverbs with infinite hold, `0` when it doesn't), and is used for sleeping, for export tails, and for the reverb tails on stop (anticipative processing). LV2 has no tail; its adapter reports infinite, so silence detection on the outputs decides.
- A plugin whose tail changes, e.g. with its reverb time, calls `HostTail::tailChanged`; the proxy caches the tail and reads it again then (CLAP's host `tail.changed`, AU's `TailTime` property listener; the VST3 adapter reads `getTailSamples` again after every restart and reports a change).

## Editors across processes

Plugin editors are windows of the host process (#69); GNUbase never embeds a plugin window in one of its own windows across processes, except for a docked editor on X11 ([features/plugin-editor-windows.md](features/plugin-editor-windows.md#docked-editors)), where a parent ties nothing to its child's process. On Windows a parent/child or owner/owned relationship between windows of different threads, and so of different processes, attaches the threads' input queues, transitively ([The Old New Thing, 2013](https://devblogs.microsoft.com/oldnewthing/20130412-00/?p=4683)). A hanging plugin editor could then freeze GNUbase's UI, which rule 3 forbids.

GNUbase opens and closes an editor with `plugin.openEditor` and `plugin.closeEditor` and resizes it with
`plugin.resizeEditor`, background jobs on the host manager's job thread that announce `plugin.editorOpened`,
`plugin.editorResized` and `plugin.editorClosed`. The engine tracks each slot's open editor, including its size and
whether the plugin shows it: opening an open editor is a no-op that answers its current state without an event, and
closing a closed one is a no-op without an event; resizing an open editor updates the tracked size and resizing a
closed one fails before calling the plugin, and when the slot's plugin is removed, replaced, fails or reloads, the
editor closes once. A plugin's `HostGui` requests update that state too: `guiRequestResize` updates the tracked size
and announces `plugin.editorResized` when it changes, `guiRequestShow` and `guiRequestHide` change `shown` and announce
`plugin.editorShown` or `plugin.editorHidden` once each, and `guiClosed` closes the tracked editor and announces
`plugin.editorClosed`; it always destroys the GUI and hides it only when the plugin didn't report destroying it itself
(CLAP asks the host to destroy a GUI the plugin reports destroyed). The proxy forwards the `Gui` calls over the
control connection to the plugin's adapter in its host process, and `CheckedPlugin` checks them on the main thread
after `init`. The proxy itself adds `GuiCapture`, a picture of the editor's frame window, and `GuiDock`, which puts
that window over an area of another one; no plugin implements them.
[features/plugin-editor-windows.md](features/plugin-editor-windows.md) says what of the following exists.

- `Gui` is CLAP's editor interface: supported window APIs (Win32, Cocoa, X11, Wayland), embedded or floating, create and destroy, scale, size and resizing, parent, transient owner, show and hide. VST3, AU, LV2 and FST editors are embedded views; CLAP editors can be either.
- The host process creates a top-level **frame window** per editor and embeds the plugin's view in it, so parent and child are in the same process and thread. The frame has no relationship to any GNUbase window that the OS would turn into shared input; the host process keeps it in front of GNUbase's windows by other means, per OS (#69):
  - **Windows:** an unowned top-level window, kept off the taskbar (`WS_EX_TOOLWINDOW`). Owned windows would attach the input queues just as child windows do, so they are ruled out. While GNUbase or one of its host processes is the active application, the host process keeps its frames topmost, and it drops topmost when another application becomes active; Windows tells it (`EVENT_SYSTEM_FOREGROUND`), so GNUbase needn't, and it tells it of GNUbase's windows being minimized and restored (`EVENT_SYSTEM_MINIMIZESTART`, `EVENT_SYSTEM_MINIMIZEEND`), with which the frames hide and show.
  - **macOS:** a window level above GNUbase's normal windows while GNUbase or the host process is active. The host process runs as an accessory application (no Dock icon, no menu bar of its own). macOS tells it nothing of GNUbase's windows being minimized, so Kuhbeat publishes that as the state of a system notification (`platform/minimizednotice.h`), with which the frames hide and show.
  - **X11:** `WM_TRANSIENT_FOR` GNUbase's window, which needs only the window id (64 bits) and attaches nothing.
  - **Wayland:** xdg-foreign: the UI hands the engine the handle of GNUbase's window, a string (`plugin.setEditorOwner`, `WindowHandle::exported`), and the host process imports it and makes its frame a child of that window with `set_parent_of`. This works only between native Wayland windows: an XWayland frame, which X11 editors need, can't be linked to GNUbase's Wayland window. So with GNUbase running natively on Wayland, the editors that can (VST3's from version 3.8 on) open on Wayland, and X11 editors are plain floating windows. Wayland clients also can't position their windows, so the compositor places frames, and nothing can be glued to a frame (see the editor header below).
- **Key commands:** while an editor has the focus, its keys go to the host process, so without forwarding space wouldn't start playback, and on macOS the host process would be the active application for the menu's key equivalents too. The host process forwards key presses the editor doesn't handle to GNUbase (`HostGui::guiKeyUnhandled`, a `KeyEvent` with the USB HID scancode SDL uses, the character and the modifiers), and GNUbase runs the key command bound to them as if its own window had the focus. How it finds the keys the editor didn't handle depends on the OS: on macOS a key event that travels the responder chain up to the frame window is unhandled; on X11, the frame keeps the keyboard focus while the plugin's window selects no keys, and forwards those it gets. On Windows the host process's message loop sees every key before the plugin's window does and forwards it unless that window wants it (`WM_GETDLGCODE`), as edit controls and the views of common plugin frameworks do; the frame forwards the keys that such views send on to it, and so does a floating editor's own window, which has no frame, for the views in it. VST3's `IPlugView::onKeyDown` isn't called ([features/plugin-editor-keys.md](features/plugin-editor-keys.md)). The host process needs no list of the keys bound to commands.
- **The editor header** (activate, bypass, read and write automation, A/B, side-chain, preset browser, functions menu: pp. 563–565) belongs to GNUbase's UI. On Windows it is a slim window of its own glued above the frame, which the host process reports moves and resizes for (`GuiFrame::guiFrameBounds`, `plugin.editorFrame`; [features/plugin-editor-windows.md](features/plugin-editor-windows.md#header)). Elsewhere no header shows: only the Windows frames tell GNUbase where they are, and on Wayland windows can't be glued together in any case.
- **Scaling:** the host process knows the scale of the monitor its frame is on and when it changes (rule 10); GNUbase tells it only the UI scale times the plug-in's own factor (User Interface Scaling, p. 565, `plugin.setEditorScale`). The adapter passes both on as one (`guiSetScale`, VST3's content scale, LV2's scale option). For a plugin that refuses it, the host process makes a frame without per-monitor DPI awareness, so the OS scales it ([features/plugin-editor-windows.md](features/plugin-editor-windows.md#scaling)). For plugins that take the scale but don't draw at it, the per-plugin "allow window to be resized" setting (p. 565, `plugin.setAllowWindowResize`) makes the host process run that editor without per-monitor DPI awareness, so the OS scales it.
- **Resizing** goes through `guiCanResize`, `guiAdjustSize` and `HostGui::guiRequestResize`; the host process resizes its frame and reports the new size to GNUbase, which tracks it and announces `plugin.editorResized`.
- **Testing and remote control:** the host process captures its frame windows as images and injects input into them on request, so MCP's UI tools reach plugin editors too (#58, #69, #75). Every plugin also has GNUbase's **generic editor**, drawn from the parameter infos, which tests and agents can drive without pixels.
- **GNUbase's parameter menu in the editor:** when the user right-clicks a knob, VST3 editors ask the host for its menu (`IComponentHandler3::createContextMenu`) and CLAP editors use the host's context menu extension. Both go to `HostContextMenu`: the plugin fills its own menu with GNUbase's entries (automation, remote controls) and runs one, or GNUbase pops its menu up at the click. An editor that adds entries of its own to GNUbase's popup uses `HostMenuPopup`: `popUpHostMenu` takes them as `MenuItem`s and returns at once with the popup's id, and `MenuPopup::hostMenuClosed` reports later that the popup closed and which of the plugin's entries was chosen, if any; GNUbase runs its own entries itself. The call never waits for the user, since that would block the main thread of the host process and every plugin in it. Until the popup closes, the adapter keeps what it needs to run an entry, such as VST3's reference-counted targets. Closing the editor drops it, and a later choice is ignored, since VST3 allows a target's call only while the plugin's view exists; both adapters and the stub in the host process do so in `guiDestroy`. A plugin has one popup at a time: a new one, with or without entries of the plugin, replaces it, and the id tells a late report of an earlier one apart.

## Split across the engine and the host process

### Connections

How plugins are grouped into host processes is a user setting (rule 3: shared, per vendor, per plugin, per instance; #64). Whatever the grouping, the engine talks to a host process over two kinds of IPC connections (#62), as the plugin host process of #64 implements them:

- **One control connection per host process.** Every main-thread call to one of its plugins is a request with a request id and the **instance id** of the plugin it is for, answered by a reply; what plugins ask of the engine (restart, rescans, state changed, ...) comes back as notifications with their instance id. One **plugin control thread** per host process on the engine side reads the replies and notifications and watches the process; main-thread calls send their request and wait for the reply with a timeout. In the host process, its main thread runs the control loop and is the plugins' main thread.
- **One audio connection per active plugin instance.** The engine creates it when it activates the plugin, sized for the plugin's active ports and its maximum block size, and names it in the activate request; it goes away when the plugin is deactivated. Each instance's blocks are processed by a real-time thread of its own in the host process. So every plugin has its own deadline, a slow plugin never delays another one in the same process, and sharing a process doesn't serialize a parallel graph.
- A **reactivation** with other ports (a side-chain switched while inactive, a surround layout) or another block size creates a new audio connection: the segment's channels and frames are fixed when it is created. Switching ports on the audio path, for plugins that can (see "Audio ports and side-chains"), keeps the connection.
- **Handshake:** opening a connection checks the IPC protocol's own version. Then the engine sends `Hello` on the control connection with the version of the plugin messages and the plugin API's `g_apiVersion`; a host process built against other versions refuses and exits. The IPC transport (#62) therefore needs no knowledge of the plugin API, but every host process is checked against it before it gets a plugin.

### Calls

What the proxy does with each call, and what crosses the process boundary:

| Call | Path | Notes |
|---|---|---|
| `process`, `flushParams` while active, `startProcessing`, `stopProcessing`, `reset` | the instance's audio connection | per block, real-time, under the watchdog (#65); start, stop and flush are blocks without frames of their own, sent at once and answered with their status; reset is a flag of the next block. `flushParams` while active is a main-thread call: it waits for the host's late answers and the plugin to take the events, up to `Deadlines::job`, so it must not be called on an audio thread |
| `requestProcess`, `requestParamFlush` | audio connection | flags in the block's result; a plugin that doesn't process asks for the flush with a notification on the control connection |
| `setAudioPortActiveWhileProcessing` | audio connection | a message before the block |
| `init` | control connection | creates the instance; returns the descriptor, the supported extension ids, the audio ports, the note ports, the render requirement, whether ports can switch while processing, the voice info while active, and the parameter infos with their values, which the proxy caches |
| `setProcessMode`, `activate`, `deactivate` | control connection | `activate` first fetches the ports as they are (`Describe`), sizes the new audio connection for them, names it in the request and returns latency, tail and voice info |
| `paramValue` | none | from the engine's mirror |
| `paramValueToText`, `paramTextToValue` | control connection | the proxy keeps the texts of values until any parameter's value or the channel's info changes, the plugin notifies the engine of anything, a state or preset is loaded or the instance is replaced, as a text may depend on any of them |
| `keySwitches`, `noteNames`, `noteExpressions` | control connection | asked each time (`KeySwitches`, `NoteNames`, `NoteExpressions`), so they follow the instance's preset; note expressions with a broken range, default or id are left out |
| `applyAudioPortRequests`, `setAudioPortActive` | control connection | while inactive; the plugin asks for a ports rescan when it changed them, and `Describe` fetches them |
| `voiceInfo` | none | from the cache, valid while the plugin is active |
| `remoteControlsPages` | none | from the proxy's cache, read from the instance with `RemoteControls` at init, activation, state and preset loads and rescans |
| `populateContextMenu`, `performContextMenuAction` | control connection | quick queries on the command thread, like value texts |
| `flushParams` while inactive | control connection | the host refuses it until its audio thread has handled the last Stop: after a late Stop the flush waits for that within the query deadline, and a change the host still refuses goes with the next block |
| ports, note ports and parameter infos after a rescan | control connection | fetched again (`Describe`) when the plugin asks for a rescan, by `RemotePlugin::refresh` as a job; the cache is replaced: parameter infos when their ids stay the same or the plugin is inactive, ports while inactive |
| `saveState`, `loadState`, presets | control connection | jobs on the host manager's job thread; a message larger than a ring message goes in parts, up to 256 MiB |
| `gui*` | control connection | the windows live in the host process; the editor commands run them as jobs |
| `requestRestart`, `rescan*`, `latencyChanged`, `tailChanged`, `voiceInfoChanged`, `noteNamesChanged`, `markStateDirty`, `guiRequestResize`, `guiClosed`, `guiKeyUnhandled` | control connection, host process to engine | notifications; a restart request reaches the engine's `Host` at once, the others with `RemotePlugin::refresh` (#64 has restart, rescans, latency, tail and state dirty) |
| `populateHostContextMenu`, `performHostContextMenuAction`, `hostContextMenuCanPopup`, `hostContextMenuPopup`, `popUpHostMenu` | control connection, host process to engine | questions the engine answers, see "The host's menus across processes" |
| `hostMenuClosed` | control connection, engine to host process | sent without waiting for the reply |
| `trackInfo`, `trackInfoChanged` | control connection, engine to host process | the engine sends the channel's info with the plugin's creation and pushes changes; the stub caches it for `HostTrackInfo` and calls the plugin's `TrackInfoListener` |
| `requestCallback`, timers, file descriptors, LV2 workers | none | served in the host process |
| output events (values, gestures, MIDI, note ends) | audio connection | with the block's stream frame |

`Event` and `Transport` are fixed-layout records that the IPC copies as they are; `Process` and `AudioBuffer` hold pointers and are rebuilt on each side from the shared memory.

### A plugin's texts

A plugin may give any bytes as a text, while the engine keeps its texts as JSON, in the settings and in projects, and sends them so to the UI, Lua and MCP. JSON takes only UTF-8. So the engine makes each text valid UTF-8 where it reads it from the host process, `Reader::text` in `src/plugin/remote/protocol.cpp`, for every format: a byte that isn't valid becomes U+FFFD, and what is over 1024 bytes (`g_maxText`; `g_maxErrorText` for an error message) is left off. That covers the descriptor, the names of parameters, ports, notes, key switches, note expressions, presets and remote control pages, units and value texts, menu entries and errors.

Two kinds of text also identify something to the plugin:

- **Plugin ids.** The engine has the changed id. When it asks for that plugin, the host process looks for the one whose own id reads as this (`Formats::create`).
- **A preset's location and key.** They are never changed. A preset where one isn't valid UTF-8 is left out of the list, with a warning in the log.

An adapter that knows the encoding of its format's texts converts them first, as the FST adapter does with Latin-1.

### The host's menus across processes

A plugin that asks for GNUbase's menu wants the answer at once, so these calls are **questions**: the one case where the host process waits for the engine.

- `Create` tells the host process whether the engine's `Host` has `HostContextMenu` and `HostMenuPopup`; the stub offers the plugin only those.
- The stub sends the question with an id of its own and waits for the `Answer` with that id, for one second at most (`g_answerTimeout`). All questions share that second until the host's main loop has handled the engine's requests that wait, so after an unanswered one the next fail at once. A plugin that runs a modal loop of its own inside a request therefore has one second for all its questions until that loop ends and the request returns. Each question carries the milliseconds that are left. Requests of the engine that arrive meanwhile are kept and handled in order once the plugin's call has returned. The command thread's quick calls to that host process (`Deadlines::query`, 2 s) can therefore wait up to a second behind a question, but are still answered in time; audio threads never wait for one. Without an answer in time the plugin gets no menu, and an answer that comes later is dropped.
- In the engine, the plugin control thread only puts the question aside; `RemotePlugin::refresh` answers it on the host manager's job thread before anything else, and leaves out questions that are over and those of an instance that was replaced. The host's main thread sends nothing while it waits, so any later message of its process shows that the question is over (`HostConnection::waitsFor`). Outside a request, e.g. after a click in the plugin's editor, no such message may follow, so a question is also over once the time it carries (a second at most, whatever the host process says) has passed since it arrived in the engine. The plugin's wait begins a moment earlier, when it sends the question: one that is answered within that moment before the end still reaches the engine's menu, though the plugin has given up. A question that a plugin asks while that thread waits for the plugin's host process, e.g. in its `init`, therefore goes unanswered, and so does one whose host process has died.
- The entries from a host process are checked: at most 1024, labels made valid UTF-8 of at most 1024 bytes like all of a plugin's texts (see above), and every submenu that begins ends (`validMenu`, which also has the host process refuse a menu with other labels before it is sent). A question larger than such a menu is dropped (`g_maxQuestion`).
- No side waits while the menu is open. `hostMenuClosed` goes to the host process without waiting for a reply, only for room on the connection, and does nothing once the plugin has failed. The stub passes it on only for the instance's open popup, and a choice only if it is one of the entries the plugin offered and enabled, so a popup from before a move or a reload reaches no plugin. A popup without entries of the plugin replaces the open one there too, and closing the editor drops it.
- If the plugin gives up while the engine opens a popup, or in the moment before (see above), the popup is open though the plugin doesn't know it, and choosing one of the plugin's entries in it reaches nobody. Closing it is up to the engine's side of the menu, which is still to come (#2741).

### The plugin block record

A block is a set of messages on the audio connection's event ring followed by the block itself in its block ring (#62): the IPC's block header carries sequence, position, frames, channel count and the number of messages that belong to the block, and the messages carry everything else. Everything is little-endian, without pointers, and every size is `static_assert`ed. The fields match `ProcessInfo` and `ProcessResult` of #64; the transport count and the dropped events take their reserved fields.

**Engine to host process,** in this order:

1. `ProcessInfo`, 16 bytes, then one 64-bit constant mask per input port:

   | Offset | Field | Type | |
   |---|---|---|---|
   | 0 | `steadyTime` | int64 | stream frame of the block's first frame, -1 unknown |
   | 8 | `flags` | uint32 | `Start` (call `startProcessing` first), `Stop` (call `stopProcessing`), `Reset` (call `reset` first), `Flush` (a block of 0 frames: call `flushParams` instead of `process`) |
   | 12 | `mode` | uint8 | `ProcessMode` of the block, for information |
   | 13 | `portCount` | uint8 | input ports, so constant masks that follow |
   | 14 | `transportCount` | uint16 | transport segments that follow; at least 1 when the block has frames |

2. `transportCount` `TransportSegment`s (72 bytes each: offset, reserved, the 64-byte `Transport`), the first at offset 0.
3. A message to switch a port on or off, for plugins that switch ports while processing.
4. The input events, each an `Event` of 56 bytes as it is, a `Sysex` event followed by its bytes.
5. The block: the active input ports' channels one after the other, in port order.

**Host process to engine,** the answer to the block with the same sequence:

1. `ProcessResult`, 8 bytes, then one 64-bit constant mask per output port:

   | Offset | Field | Type | |
   |---|---|---|---|
   | 0 | `status` | uint8 | `ProcessStatus` |
   | 1 | `portCount` | uint8 | output ports, so constant masks that follow |
   | 2 | `droppedEvents` | uint16 | output events the host process couldn't pass on, saturating; the engine logs them |
   | 4 | `flags` | uint32 | `RequestProcess` (1), `RequestParamFlush` (2) |

2. The output events, as above.
3. The block: the active output ports' channels one after the other.

**The port-to-channel map** isn't part of a block: it is fixed when the audio connection is created. The activate request lists each port with its channel count and whether it is active, in port order; a block holds the active ports' channels in that order, and an inactive port has none. A plugin that switches ports while processing gets every port in the map, and a port it switched off carries silence with its constant mask set. Event and sysex capacities are agreed at activation too (`EventList`s of the same capacity on both sides).

## Format mapping

The tables name each format's own functions and flags. Where a format has no equivalent, the adapter does what the last column of the row says, or the engine does it for every plugin.

### Lifecycle and processing

| API | CLAP | VST3 | AU (v2 / v3) | LV2 | FST |
|---|---|---|---|---|---|
| `Factory` | `clap_plugin_factory` | `IPluginFactory` (2, 3) | the bundle's `Info.plist` and `AudioComponentRegister` / `AudioComponentFindNext` | lilv's world and plugin list | `VSTPluginMain`; shell plugins via `effShellGetNextPlugin` |
| `init` | `init` | `IComponent::initialize`, controller created and connected (`IConnectionPoint`) | `AudioComponentInstanceNew` / `instantiate` | `instantiate` at 48 kHz | `effOpen` |
| `activate` | `activate` | `setupProcessing` (`kSample32`, max block, process mode), `setBusArrangements`, `activateBus`, `setActive(true)` | stream formats, `MaximumFramesPerSlice`, `AudioUnitInitialize` / `allocateRenderResources` | `options` (block lengths), `connect_port`, `activate`; another sample rate or longer blocks instantiate again and restore the state | `effSetSampleRate`, `effSetBlockSize`, `effMainsChanged(1)` |
| `startProcessing` / `stopProcessing` | same | `setProcessing(true/false)` | none | none | `effStartProcess` / `effStopProcess` |
| `reset` | `reset` | `setProcessing(false)` then `true` | `AudioUnitReset` / `reset` | none: all sound off and all notes off on every MIDI input | none: all notes off and all sound off before the next block |
| `process` | `process` | `process` with `ProcessData` | `AudioUnitRender` with a render callback for the inputs / `internalRenderBlock` | `run` (in sub-blocks, see "Events and notes") | `processReplacing` |
| constant masks | `constant_mask` | `silenceFlags` | none: computed by the adapter | none | none |
| status | `clap_process_status` | always continue | always continue | continue; with an audio input and no MIDI output, `ContinueIfNotQuiet` | always continue |
| `setProcessMode` | `render.set` on the main thread; prefetch maps to realtime | `processMode` in `setupProcessing`: `kRealtime`, `kPrefetch`, `kOffline` | `OfflineRender` property while uninitialized / `isRenderingOffline` | `lv2:freeWheeling` port, set in every `run` from the mode | the answer to `audioMasterGetCurrentProcessLevel` |
| transport | `clap_event_transport` per segment | `ProcessContext` per sub-block, only the fields the component asks for with `IProcessContextRequirements` (a component without it gets the full context) | host callbacks / `musicalContextBlock`, `transportStateBlock` | `time:Position` atom | `audioMasterGetTime` (`VstTimeInfo`) |
| steady time | `steady_time` | `continousTimeSamples` | the render timestamp's sample time | none | none |
| `requestRestart` | `request_restart` | `restartComponent` (`kReloadComponent`, `kIoChanged`, `kLatencyChanged`); after a restart for new buses the adapter reads them again and calls `rescanAudioPorts` | property listeners | none | `audioMasterIOChanged` |
| `requestCallback` | `request_callback` | none (adapter-internal) | none | none | none |

### Ports and events

| API | CLAP | VST3 | AU | LV2 | FST |
|---|---|---|---|---|---|
| `AudioPorts` | `audio-ports` | audio buses, `kMain` / `kAux`, speaker arrangements | elements, channel layouts, supported channel counts | `lv2:AudioPort`s and port groups | `numInputs`, `numOutputs`, in pairs |
| `ConfigurableAudioPorts` | `configurable-audio-ports` | `setBusArrangements` | `SupportedNumChannels`, `AudioChannelLayout` | none | not yet (`effSetSpeakerArrangement`): stereo ports |
| `AudioPortsActivation` | `audio-ports-activation`; on the audio thread if `can_activate_while_processing` | `activateBus`, inactive only | enabling elements, while uninitialized | none: the adapter passes silence | none: the adapter passes silence |
| `NotePorts` | `note-ports` with dialects | event buses | `MusicDevice` / MIDI input, `SupportsMPE`; MIDI 2.0 event lists (v3) | `atom:AtomPort` with `midi:MidiEvent` | `effCanDo("receiveVstEvents")` |
| notes | `CLAP_EVENT_NOTE_*` | `kNoteOnEvent`, `kNoteOffEvent` with note ids | `MusicDeviceMIDIEvent` / MIDI event blocks | MIDI in an atom sequence | `VstMidiEvent` via `effProcessEvents` |
| expressions | `CLAP_EVENT_NOTE_EXPRESSION` | `kNoteExpressionValueEvent`, `INoteExpressionController`; custom types as the plugin's own expression ids | MPE / MIDI 2.0 | pressure as MIDI 1.0 poly pressure, no others | MPE |
| MIDI CC, pitch bend, pressure | `CLAP_EVENT_MIDI` | `IMidiMapping2` or `IMidiMapping` to parameters, cached on the main thread and read again on `restartComponent(kMidiCCAssignmentChanged)`, reported back as `DontRecord` value events; `kPolyPressureEvent`; legacy CC output | MIDI | MIDI | MIDI |
| sysex | `CLAP_EVENT_MIDI_SYSEX` | `kDataEvent` | `MusicDeviceSysEx` | MIDI in an atom sequence | `VstMidiSysexEvent` |
| MIDI output | output events | output event bus | MIDI output callback / block | output atom port | `audioMasterProcessEvents` |
| `HostNotePorts` | `note-ports.rescan` | `restartComponent(kIoChanged)` | property listeners | none | `audioMasterIOChanged` |
| `NoteNames` | `note-name` | `IUnitInfo` program pitch names | none | none | none |
| `HostNoteNames` | `note-name.changed` | `IUnitHandler::notifyProgramListChange`, passed on as a parameter rescan, after which the engine reads the names again | none | none | none |
| `KeySwitches` | none | `IKeyswitchController`: each key switch's title and `keyswitchMin` | none | none | none |
| `NoteExpressions` | none | `INoteExpressionController`: predefined types as the common expressions in the wrapper's units, others as the plugin's own with normalized values, no text types and no MIDI 2.0 note-on or note-off attributes | none | none | none |

### Parameters

| API | CLAP | VST3 | AU | LV2 | FST |
|---|---|---|---|---|---|
| id | `clap_id` | `ParamID` | `AudioUnitParameterID` / 64-bit `AUParameterAddress` (open question) | FNV-1a hash of the control port's `lv2:symbol` | index |
| range, steps | plain `min`, `max`; stepped: `max - min` steps | normalized 0 to 1 for every parameter; `stepCount` | plain `minValue`, `maxValue`; indexed: `maxValue - minValue` steps | plain `lv2:minimum`, `lv2:maximum`; `lv2:integer`: `maximum - minimum` steps | normalized 0 to 1 |
| module | `module` | unit path (`IUnitInfo`) | clumps / parameter groups | port groups | none |
| unit | none | `ParameterInfo::units` | the parameter's unit | `units:unit` | `effGetParamLabel` |
| flags | `CLAP_PARAM_*` | `kCanAutomate`, `kIsReadOnly`, `kIsWrapAround`, `kIsList`, `kIsHidden`, `kIsBypass` | `kAudioUnitParameterFlag_*`; the `BypassEffect` property as a parameter | `lv2:integer`, `lv2:enumeration`, `lv2:toggled`, `pprops:notAutomatic`, output ports read only | `effCanBeAutomated` |
| value text | `value_to_text`, `text_to_value` | `getParamStringByValue`, `getParamValueByString` | `ParameterStringFromValue`, value strings | scale points, otherwise number and unit | `effGetParamDisplay` (current value only) |
| host changes | `CLAP_EVENT_PARAM_VALUE` | `IParameterChanges` queues | `AudioUnitSetParameter` (split at changes) / schedule parameter block | control ports (split at changes) | `setParameter` (split at changes) |
| modulation | `CLAP_EVENT_PARAM_MOD` | none: values | none: values | none: values | none: values |
| plugin changes, gestures | output events, `CLAP_EVENT_PARAM_GESTURE_*` | `IComponentHandler` `beginEdit`, `performEdit`, `endEdit` | parameter listener with begin and end gesture events / parameter observers | UI port writes, `ui:touch` | `audioMasterBeginEdit`, `audioMasterAutomate`, `audioMasterEndEdit` |
| `rescanParams` | `params.rescan` | `restartComponent(kParamValuesChanged, kParamTitlesChanged)` | parameter list property change | none | `audioMasterUpdateDisplay` |
| `RemoteControls` | `remote-controls` | `IXmlRepresentationController` where offered | none | none | none: GNUbase pages the first automatable parameters |

### State, presets, latency, tail

| API | CLAP | VST3 | AU | LV2 | FST |
|---|---|---|---|---|---|
| `State` | `state`, `state-context` | component and controller state as a `.vstpreset` | `ClassInfo` / `fullState` as an `.aupreset` | state interface, as Turtle | `effGetChunk`, `effSetChunk`: the bank as an `.fxb`, for a preset the program as an `.fxp`; or parameter values as an `.fxp` |
| `markStateDirty` | `state.mark_dirty` | `IComponentHandler2::setDirty` | none | none | none |
| `Presets` | preset discovery factory, `preset-load` | program lists, `.vstpreset` files | factory presets, `.aupreset` files, user presets (v3) | `pset:Preset`s | programs (`effSetProgram`, `effGetProgramNameIndexed`) |
| `Latency` | `latency` | `getLatencySamples` | `Latency` (seconds) | latency output port | `initialDelay` |
| `Tail` | `tail` | `getTailSamples` | `TailTime` (seconds) | none: infinite | `effGetTailSize` |
| `HostTail` | `tail.changed` | none: read again after every restart | `TailTime` property listener | none | none |
| `LowLatency` | GNUbase's `org.gnubase.low-latency/1` | the parameter that `IParameterFunctionName` names for `kLowLatencyMode` | none | none | none |
| `Render` | `render.has_hard_realtime_requirement` | none | none | `lv2:isLive` | none |
| `HostTrackInfo`, `TrackInfoListener` | `track-info`, the plugin's `changed` | `IInfoListener::setChannelContextInfos`, called again on changes | `ContextName` | none | none |
| `Voices`, `HostVoices` | `voice-info`, `voice-info.changed` | none | none | none | none |
| `ContextMenu` | `context-menu` (plugin side) | none | none | none | none |
| `HostContextMenu` | `context-menu` (host side): populate, perform, popup | `IComponentHandler3::createContextMenu`: GNUbase's entries in an `IContextMenu`, which the editor pops up | none | none | none |
| `HostMenuPopup`, `MenuPopup` | `context-menu`: the host's `popup` with the plugin's `populate` and `perform` | `IContextMenu::popup` with items the plugin added, and their `IContextMenuTarget`s | none | none | none |
| `ThreadCheck` | `thread-check` | adapter-internal | adapter-internal | adapter-internal | adapter-internal |

### Editors

| API | CLAP | VST3 | AU | LV2 | FST |
|---|---|---|---|---|---|
| create | `gui.create` (embedded or floating) | `createView("editor")`, `attached` | Cocoa view factory / `requestViewController` | a UI of the platform's type (`ui:X11UI`, `ui:CocoaUI`, `ui:WindowsUI`), through the host's own UI loader | `effEditOpen` |
| size, resize | `get_size`, `can_resize`, `adjust_size`, `set_size`, `request_resize` | `getSize`, `canResize`, `checkSizeConstraint`, `onSize`, `IPlugFrame::resizeView` | the view's frame | `ui:resize` | `effEditGetRect`, `audioMasterSizeWindow` |
| scale | `set_scale` | `IPlugViewContentScaleSupport` | the OS | `ui:scaleFactor` option | none: OS scaling |
| idle and timers | `timer-support`, `posix-fd-support` | `IRunLoop` (Linux) | the main run loop | `ui:idleInterface` | `effEditIdle` |
| keys the editor didn't handle (`guiKeyUnhandled`) | the host process's event loop | `IPlugView::onKeyDown`, `onKeyUp` return false | the responder chain reaches the frame | the host process's event loop | the host process's event loop |

## GNUbase extensions

Features beyond any single format go into extensions under the same mechanism. Built-in plugins implement them; third-party plugins opt in through their format, for example a CLAP extension or a VST3 interface defined by GNUbase, which the adapter offers as the wrapper extension. [plugin-extensions.md](plugin-extensions.md) (#154) has the rules, the first such CLAP extension and the proposals for the next ones:

- **`gnubase.low-latency`** (`LowLatency`): a mode for playing live without look-ahead, so the plugin's latency drops.
  While latency is constrained for live playing (p. 994), the engine turns it on for plugins on live paths and reads
  their latency again; plugins without it, or that refuse it, are bypassed on those paths, as in the reference. Effects
  on send channels are left alone. The proxy and stub carry it to plugins in host processes, including across moves and
  reloads. CLAP plugins opt in with `org.gnubase.low-latency/1` ([plugin-extensions.md](plugin-extensions.md)).
  It is the host's switch on top of the plugin's own setting: turned off, the plugin is as the user had it, and so is an
  instance that loads a state saved while it was on. The VST3 adapter keeps the parameter's own value for that, in the
  `.vstpreset` in a chunk of its own (`GNUl`).
- **`gnubase.key-switches`** (`KeySwitches`, #1114): the key switches of an instrument's loaded preset, each a name and a key, which Import Key Switches makes the sound slots of a new articulation map (reference manual p. 1284, [articulation-maps.md](features/articulation-maps.md)). Of the built-in instruments only the test synth reports some, for tests. The VST3 adapter offers it for a controller with `IKeyswitchController` and an event input, and the proxy and stub carry it to plugins in host processes (#1988), asking the instance each time, so the key switches are those of the preset it has now. Import Key Switches asks the running instance of the track's plugin instrument.
- **`gnubase.random-access`** (`RandomAccess`, #185): the plugin edits audio files as a whole. One instance renders the
  edited audio of a file at the transport's position, another one has the editor of one or several files and plays only
  previews. Its state is its edits then, and `setMusicalContent` gives it the project's tempo,
  bar signatures, key signatures and chords ([extensions.md](features/extensions.md)). The CLAP and VST3 adapters offer
  it for plugins with ARA 2. Its playback requests reach the engine through the `HostPlayback` host extension.
- **Inline display** (proposed): a small display that the mixer draws in the plugin's slot, such as a compressor's curve. The plugin hands over the curves' points, as in CLAP's draft `mini-curve-display`, which maps to it, and the UI draws them in the theme's colors; the LV2 inline-display extension maps to it with a bitmap.
- **Controller hints** (proposed): which parameters a plugin suggests for hardware controllers and the remote controls, beyond pages of eight.
- **`gnubase.builtin.tempo-map`** (`processors::HostTempoMap`, built-in plugins only): the engine's tempo map for the block, so the built-in MIDI effects find the tempo at any frame, also under ramps (#1380). A plugin in a host process can't share the engine's map; third-party MIDI effects need the map in the transport or an extension that carries it.
- **Deterministic rendering**: a seed for a plugin's random generators, set by the engine for offline rendering, so renders and tests with that plugin are bit-identical (rule 6). Built-in plugins never use unseeded randomness anyway.

Features that need no extension, because the engine builds them on the core for every plugin: suspending processing on silence, bypass with latency-compensated crossfades, activating and deactivating a plugin, A/B settings, copy and paste of settings, default presets, insert chain presets, the generic editor, side-chain switches and output activation.

## Decisions

- **Sub-block splitting** (open question 5, #70): formats without sample-accurate parameter changes are processed in
  sub-blocks split at parameter changes, with a fixed minimum sub-block of 32 frames (`plugin::g_minParameterSubBlock`,
  a constant, not a setting), so frequent automation stays cheap and rendering is bit-identical for any thread count.
  CLAP and VST3 keep their sample-accurate events untouched.
- **Automation interpolation** (open question 6, #70): VST3 adapters get the engine's automation breakpoints (segment
  start and end with their sample offsets; the plug-in interpolates linearly between them), while other formats get
  sampled values. Curved segments get a point every 32 frames. A linear segment rendered through a VST3 test plugin
  and a CLAP one nulls within tolerance (`tests/pluginautomationnull_tests.cpp`).

## Open questions

1. **64-bit samples.** The API is float only, like the engine. CLAP and VST3 offer double precision; it can be added as a port flag later without changing anything else.
2. **Process mode changes** (decided): a main-thread call while inactive, so a restart; a slot that moves from the prefetch to the live path keeps its mode until the next stop (see "Process"). If disk-streaming samplers misbehave with that, their slots can turn prefetching off.
3. **AUv3 parameter addresses** are 64-bit. Use them directly when they fit in 32 bits, otherwise a table built from a stable hash and saved with the state?
4. **DAWproject parameter ids** are signed 32-bit integers, VST3's are unsigned. Store them as their two's complement, as other hosts do? To check with #72.
5. **The plugin control thread**: decided in #64: one per host process connection (`plugin::remote::HostConnection`). It reads replies and notifications; main-thread calls send their request and wait for the reply with a timeout.
6. **The editor header**: a glued GNUbase window, or drawn by the host process (#69)?
7. **CLAP's thread pool** extension: the host process serves it with its own workers within the block's deadline. How many, per host process or per instance (#67)?
8. **MIDI 2.0**: should notes and expressions be replaced by MIDI 2.0 packets as the engine's internal note format, or stay CLAP-like with MIDI 2.0 as a dialect?
9. **Note expression ranges**: VST3 expressions are normalized and plugins can define their own. The adapter maps
   the common seven, and custom ones have ids from `g_firstPluginExpression` on, with their names and ranges in
   `NoteExpressions` (#1516). `plugin.noteExpressions` reports them in the engine, notes carry them as `plugin<id>`
   and the key editor lists and edits them ([note-expression.md](features/note-expression.md)). Open: telling the host
   that they changed (`kNoteExpressionChanged`), and texts for their values.
10. **Editors on Wayland** (decided in #69): X11 editors can't be linked to a native Wayland GNUbase window, so they are unlinked floating windows there. GNUbase doesn't run on XWayland for them, and editors that can open on Wayland do.
11. **ARA** (decided in #185): the document controller works inside the host process, which reads the audio files itself; the engine only sees `RandomAccess`. LV2 UIs that need direct access to the plugin instance work inside the host process too.

## Implementation steps

Each step comes with its tests first.

1. **This spike (#61):** the note and the header draft in `src/plugin`, with a test that adapts a built-in processor through the API.
2. **IPC transport (#62):** the audio and control connections carry `Event`, `Transport` and the plugin block record as fixed-layout records; the round-trip benchmark uses a plugin-shaped block. The plugin host's handshake checks `g_apiVersion` (#64).
3. **New: remote plugin proxy and stub** (started in #64: `src/plugin/remote` with the core, `AudioPorts`, `Params`,
   `State`, `Latency` and `Tail`, the caches and the parameter mirror; `NotePorts`, `NoteNames`, `Render`,
   `KeySwitches`, `ConfigurableAudioPorts`, `AudioPortsActivation`, `Voices`, `ContextMenu`, `RemoteControls`, `Gui`,
   `TrackInfoListener`, `LowLatency`, `NoteExpressions`, `RandomAccess` and `MenuPopup` follow; the extension-id
   coverage test checks every plugin extension except `RandomAccess`, which only plugins with ARA have, while `HostGui`
   waits for editors (#69), and the engine's side of
   `HostContextMenu` and `HostMenuPopup` for the parameter menu it shows (#2741)). Tests run a built-in plugin through proxy
   and stub in one process and compare its output with the direct path, bit for bit.
4. **New: plugin slots in the document and graph:** insert, instrument and MIDI effect slots in the document model and DAWproject, the plugin slot node (`graph::Processor` hosting a `plugin::Plugin`), sleeping on silence, bypass with crossfade, activation. Tested with built-in plugins.
5. **Built-in plugins (#114):** the existing built-in processors behind the API (`processors::BuiltinFactory`), then the mixing set. Still open: `LowLatency` for the limiter's look-ahead.
6. **Plugin host process (#64)** with the stub, hosting modes and the plugin control thread; **test plugins (#63)**.
7. **CLAP adapter (#67)**, then **VST3 adapter (#68)**, each with the format mapping above. **New: shared adapter helpers**: notes to MIDI 1.0, MPE and MIDI 2.0, splitting blocks at events, transport conversion, used by every adapter.
8. **Parameters and automation (#70)**, **delay compensation (#71)**, **state and presets (#72)**, **instruments (#73)**, **side-chains (#74)**, **editors (#69)**, **MCP tools (#75)**, **crash recovery (#65)**, **IPC budget (#76)**.
9. **More formats (#148 AU; the LV2 and FST adapters, #149 and #150, are there: [features/lv2-adapter.md](features/lv2-adapter.md), [features/fst-adapter.md](features/fst-adapter.md))** and the bridge for x86-64 plugins on Apple Silicon (#152; the others are there: [features/plugin-bridges.md](features/plugin-bridges.md)).
10. **GNUbase extensions (#154)**, per-note expressions (#176), articulations (#175).

## Alternatives considered

- **CLAP itself as the internal API.** Its C structs, extension mechanism and threading rules are what this API copies, and the CLAP adapter is almost a pass-through. But a C ABI costs C++ code a lot of boilerplate (function pointer tables, `void*` contexts, manual lifetimes) for a boundary that doesn't exist: every implementation is GNUbase code built together. GNUbase also needs things CLAP lacks (prefetch mode, fixed-layout events for the IPC, its own extensions), and adding them to an external C ABI would mean extending someone else's standard. The C++ API keeps CLAP's design and its semantics, so the mapping stays simple.
- **VST3 as the internal API.** Its split into component and controller fits a process boundary, but normalized values, COM-style interfaces and the missing extension mechanism make every other format harder to map.
- **Dynamic cast instead of extension ids.** `dynamic_cast` finds interfaces without ids, but ids are needed anyway: the proxy has to know which extensions the remote adapter supports before anyone asks, and ids version an extension without breaking older adapters.
- **Embedding plugin editors in GNUbase windows, or making them owned windows of GNUbase's.** Simple for users and common in hosts that run plugins in their own process, but on Windows a cross-process parent or owner window attaches the two processes' input queues; unowned top-level windows keep a hanging editor from freezing GNUbase.
- **One connection per plugin, control included.** Simple, and each plugin's deadline is independent, but every plugin would need a control thread of its own in the engine, and a host process would serve many control loops on its one main thread anyway. **One connection per host process, audio included**, saves segments but serializes or couples the deadlines of the plugins in a process. The hybrid keeps one control path per process, where the main thread is, and one audio path per plugin, where the deadlines are.
- **Converting notes to MIDI in the engine.** One conversion for every format, but the engine would need to know each plugin's dialect and MPE zone setup. In the adapters, the conversion happens where the format is known, with one shared helper.
