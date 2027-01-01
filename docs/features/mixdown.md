# Audio mixdown export

Exporting what busses and channels play into audio files (#115, reference manual pp. 1478–1502): the Export Audio
Mixdown dialog and Quick Audio Export. The offline rendering it builds on is `audio.render`
([architecture.md](../architecture.md#audio-processing)).

## In the engine

`src/engine/audio/mixdown.cpp` registers the export and file-format preset commands on the audio engine.

- **`mixdown.export`** renders a range of the project, in project samples (by default from the left to the right
  locator), and writes a file per bus or channel in `channels`: output busses, and audio, instrument, rack instrument,
  group and effect channels and folder tracks' group channels after their fader and panner, so a mono track panned into
  a stereo output gives a stereo file (the reference's "Inserts and Strip", p. 1484). By default it exports the main mix.
  A MIDI channel has no audio and is refused, as are channels named twice.
- **Background rendering.** `mixdown.export` returns a cancellable job immediately, using the existing jobs machinery
  ([backup.md](backup.md)). It copies the starting render snapshot, render settings, locator range and target names on
  the command thread. An export of several ranges or with the complete signal path makes what each of its renders plays,
  a compiled copy of the starting project with the channel alone or the arranger chain, in the job when the render's
  turn comes (#3007): the command thread only checks the export and takes the plugins' states, samples and the project
  once for all renders, so other clients don't wait for many channels times many ranges, and the job holds one copy at a
  time. Its job owns a separate audio engine, disk streams, sampler instruments and plugin instances,
  sharing only immutable sample reads; the live device, transport and graph keep running and other clients can send
  commands throughout. No tracks are locked for export: subsequent project edits never change the job's starting
  snapshot. The private graph renders block by block as `audio.render` does, with cycle, pre-roll, post-roll, punch and
  click disabled, and its plugins in offline mode. Its snapshot has no arranger plan, so exports, the export queue,
  freeze and render in place render the timeline range also in arranger mode, never the chain (#2948), unless
  `arrangerChains` names one. Its effects start
  without the echoes and reverb that playback left in the live ones, and no external MIDI input reaches it, as with the
  reference's Deactivate External MIDI Inputs (p. 1486) always on. `job.progress` reports rendering and file
  conversion, and `job.finished` reports completion, failure or cancellation. Cancellation and failure remove the files
  made by the job.
- **What a private render keeps.** Its snapshot is a copy of the starting one with only the selected channels or
  busses and their upstream audio and MIDI dependencies, so a field added to `RenderSnapshot` later is kept as well.
  Routing indices are remapped within that snapshot; unrelated plugins and sampler reads are left out, and so are the
  channels that another channel's solo silences or that are on disabled tracks, which play silence, unless they send
  notes into the render through a MIDI send, which plays while they are silent. The two channels that a kept channel's
  split slot plays into are kept too, also silent ones, since the slot would play into its own channel without them. A
  VCA fader keeps the channels of its own that are in the render, for its meter. A slot that was
  active in the live engine must become active in the private renderer too, or the job fails rather than silently
  exporting without that plugin; so must one still loading live, which is about to play. A plugin that fails during
  the render (its host process crashes, or answers no block for long enough to count as hung, or it fails a block) would
  leave silence in its place, so after each block the job checks the slots and fails with an error that names the
  plugin and its channel; the files made so far are removed (#2754). A bypassed slot doesn't count: it passes its
  input on, so its plugin's failure leaves no gap. The private plugins are made
  in offline mode, so that their own `setProcessMode` is offline before they are activated, and the live plugins never
  leave real-time mode for an export.
- **Group/effect children** ([routing.md](routing.md)). A private render keeps mapped child destinations and sends when
  exporting their parent, and can export a child alone with its downstream parent omitted. Child sends retain their bus
  destination while their channel indices are remapped. `tests/mixdown_tests.cpp` compares both exports, through outputs
  and through sends, sample by sample.
- **Render points.** `point` renders channels from inside their strip (before the slots, after them, before the fader,
  after the fader and before the panner, or after the panner without the fader) instead of after the fader and panner, and `tail` adds up to 60 s that end
  where the audio does, for render in place and freeze ([render-in-place.md](render-in-place.md)).
- **Path latency.** Every export skips the latency of the path it renders (plugin slots, strip look-ahead and the
  longest path into the target, or with `point` the latency up to that point), as render in place and freeze do
  ([latency-and-monitoring.md](latency-and-monitoring.md)): it renders that many more frames and drops their output, so
  the file starts at the range's start and lines up with the project timeline. Quick and queue exports do the same for
  each target ([render-in-place.md](render-in-place.md)). `tests/delaycompensation_tests.cpp` checks the alignment with
  the latency reporter plugin.
- **What sounds into the range** (#2860, p. 1490). `mixdown.export` and queue exports play from before the range and
  leave out what comes before its start, so the reverb, echoes, releases and held notes of earlier events are in the
  file as playback has them, through inserts, strips, sends and busses; the file keeps the range's start, length and
  tail. A muted event leaves no tail. The render starts at the project's start (0), so the file is the same frames of an
  export from 0 by construction. It doesn't start later, since nothing tells how far back a sound reaches: instruments
  and samplers don't report their release, a pedal holds notes past their ends, the delay with full feedback never
  ends, compressors and filters report no tail, and automation changes the tails on the way. Nor is the first event
  early enough: a generator sounds without one, and an LFO that no note retriggers runs from where the render starts.
  The cost: a range late in a long project takes about as long to export as the project up to its end, an empty
  beginning included; `job.progress` counts that part and cancelling works in it. Controllers and automation need no
  chase of their own then, since they play from there. Arranger mode changes nothing, since exports render the
  timeline; an arranger chain (`arrangerChains`) has no timeline before its first step, so its render starts there.
  Quick export starts at the first event or the chain's first step, so what a generator or a free-running LFO did
  before that isn't in it, and render in place and freeze start at their range's start
  ([render-in-place.md](render-in-place.md)).
- **The device's sample rate.** The processing graph runs at the device's rate and audio events play at the
  project's, so both export commands refuse while the device runs at another rate than the project.
- **Files.** `folder` is created if needed, once the command has checked the device, the recording, the sample rate
  and the channels, so a refusal leaves no new folder. One channel's file is `name` with the format's extension (`.wav`,
  `.aif`, `.flac`, `.mp3`, `.ogg`); several are `name - <channel name>`, the track's or bus's name, with characters that file systems
  refuse replaced by `_`. `conflicts` `unique` (the default) takes `name (2)`, `name (3)` and so on while a name is
  taken, by an existing file or by another file of the same export (p. 1482, Create Unique File Name); `overwrite`
  replaces existing files; `ask` refuses the export if one of its files exists, and is `unique` otherwise.
  `mixdown.conflicts` lists the files that an export with the given `settings`, or the saved queue's `ask` entries,
  would replace with `overwrite`, each once, so that a client can ask the user (Always Ask) and export with the answer;
  `mixdown.queueExport` takes the answer for these entries as `conflicts`.
- **Cycle markers and arranger chains** (pp. 1480-1481). `cycleMarkers` or `arrangerChains` (ids, not both) export
  these ranges instead of `start` to `end`: each channel into a file per range, called `name - <channel> - <range>`
  (the range's name, or the marker's number without one) when there are several, and with `cycleMarker` or
  `arrangerChain` in the file's result. Each range is a render of its own, one after the other in one job: the files
  are published together at the end, so a cancelled or failed export leaves none. Files of one export never replace
  each other: a name that two of them share gets a number, with `ask` and `overwrite` always the same one. A chain is rendered in arranger mode in a
  private copy of the project ([arranger.md](arranger.md)), in the order of its steps with their repeats, without
  their repeat modes (p. 1481); the project's arranger mode and active chain stay as they are.
- **Effects** (p. 1484). `processing` chooses what of the signal path a channel's file has. `insertsAndStrip` (the
  default) is the channel after its fader and panner. `dry` (Disabled) is the render point `source`, for channels only.
  `completeSignalPath` (+ Groups/Sends) is what the channel's output bus plays of the channel alone, through its
  groups and effect channels, without the bus's own fader, pre section, EQ, strip, inserts and their automation;
  `completeSignalPathMasterFx` (+ Master/Groups/Sends) has these too. The files have the bus's format, and each
  channel is a render of its own, of the project with that channel soloed alone (`completeSignalPath` in
  `renderinplace.cpp`, shared with render in place). The channels that solo keeps heard because they play into it, such
  as the senders of an effect channel or the side-chain source of its plugin, play nowhere else in that render, and
  those that it only keys as a side-chain source of an insert aren't heard. A track that monitors one of the path's
  channels passes it on, and so does a plugin whose side-chain input the channel plays or sends into (#74) and a hosted
  instrument that it keys, without the events of their own tracks, but with the notes that play the instrument
  (`leftOutTracks`, [render-in-place.md](render-in-place.md)). The returns that play an instrument's further outputs
  (#73) are channels of their own: the file of the instrument's channel leaves them out, and each has its own file when
  it is exported too, so the files add up to the mix. An output bus among the channels is its own path.
  `processing` and `point` exclude each other.
- **The editors' solos** (#3073). Every export follows Solo Editor ([midi-editors.md](midi-editors.md),
  [audio-part-editor.md](audio-part-editor.md)) and Solo Instrument ([drum-editor.md](drum-editor.md)) as playback
  does, whatever its range and `processing`: of the tracks they affect, the files have only the soloed parts and
  sounds. The solos are those of the live project when `mixdown.export`, `mixdown.quickExport` or
  `mixdown.queueExport` starts, the moment of the rest of the export's state, not when an entry was added to the queue;
  closing the editor later doesn't change them. Exports follow the editors' independent track loops too, with the
  project's cycle that starts them anew. Render in place and freeze ignore them all
  ([render-in-place.md](render-in-place.md)).
- **Renders that compile a project of their own** (arranger chains, the complete signal path, render in place, freeze
  and bounce where they change what plays, and those with MIDI tracks that play into an external instrument's device,
  [external-hardware.md](external-hardware.md)) compile an edited copy of the live `Project` (`AudioEngine::setProject`,
  `Engine::prepareMixdown`), never `project.get`'s JSON parsed: that lacks what isn't in the project file, such as the
  solos, the track loops and the parameters that hosted plugins reported, without which their automation and modulators
  don't play.
- **Formats** (pp. 1495–1500): `format` `wav`, `aiff` or `flac`, written by `AudioFileWriter`; `sampleFormat`
  `int16`, `int24` (the default), `int32`, `float32` or `float64`, the names `project.set` uses for the record bit
  depth. AIFF takes the integer ones, FLAC 16 and 24 bits. `sampleRate` converts from the project's rate with the
  same r8brain resampler as imports (`Resampler`), so a file at another rate has `Resampler::outputLength` frames.
- **WAV compatibility and FLAC compression** (pp. 1484, 1497, 1499–1500). WAV-only `waveExtensible` defaults to true:
  multichannel files use an extensible header, while false writes a plain PCM or IEEE float header without changing
  speaker order or samples. WAV-only `rf64` defaults to true, allowing automatic RF64 promotion beyond 4 GB; false
  refuses a write that would exceed the plain WAV limit. A failed conversion removes its staging and reservations and
  preserves existing overwrite destinations. FLAC-only `flacCompression` ranges from 0 to 8, defaulting to 5; it trades
  encoding work for compression and leaves decoded audio unchanged. Other file types refuse these options. The writer
  uses the existing FLAC encoder, with no new dependency. Quick export, render in place and recording keep their
  defaults.
- **MP3 and Ogg Vorbis** (#2412, pp. 1498–1501). The lossy formats `mp3` and `ogg` are encoded from the 32-bit float
  part file, so they ignore `sampleFormat` and `dither`. The files decode to exactly the export's length, at its level,
    except at MP3's lowest bit rates.
  - MP3 (LAME) has a constant bit rate, `mp3BitRate` in kbit/s (default 128, which the manual calls good for stereo), and
    the sample rates 8000 to 48000 Hz of its three MPEG versions, each with its own bit rates. An MP3 file has one or two
    channels. A rate, bit rate or surround source that doesn't fit is refused before anything is written; Split Channels,
    Mono Downmix and L/R Channels from Surround make one that does. LAME turns the audio down by up to 5 % at the lower bit
    rates; the writer makes up for it. Its first frame tells decoders how much silence the encoder added.
    At the lowest bit rates that frame is too small for it, so LAME leaves it out: for stereo at 44.1 and 48 kHz these
    are 32 to 56 kbit/s. Such files start some 25 ms late and are longer than the export.
  - `mp3HighQuality` (High-Quality Mode, p. 1499) uses LAME's near-best, slower algorithms and chooses the sample rate
    itself, ignoring `sampleRate`: the project's, or 44.1 or 48 kHz if MP3 doesn't have that.
  - Ogg Vorbis (libvorbis) has a variable bit rate that follows `oggQuality`, a whole number from -1 to 10 (default 3), at
    sample rates up to 200 kHz. Surround files store their speakers in Vorbis's order, such as L C R Ls Rs LFE; an LFE
    channel keeps only its low frequencies. A layout that Vorbis doesn't have, such as LRCS, uses the same order, but
    players take its channels for those of the layout that Vorbis has with as many. GNUbase doesn't: where the order isn't
    that layout's, the comment `GNUBASE_CHANNEL_ORDER` has, for each channel of the exported format, the file's channel
    it is (from 0), and the reader goes by it (#3117). So After Export and a later import play every layout on the speakers
    it was exported from. Files of such layouts exported before #3117 don't have the comment. A program that changes the
    channels but keeps the comments leaves a wrong one, and of a file of chained streams only the first stream's counts.
  - `tags` has the texts `title`, `artist`, `album`, `year`, `genre`, `track` and `comment`, for both formats: an
    ID3v2.4 tag with UTF-8 texts in MP3 files, comments (`TITLE`, `DATE`, `TRACKNUMBER` and so on) in Ogg Vorbis files.
    Empty ones are left out. Other formats refuse them.
- **Broadcast Wave chunk** (#580, p. 1615). `broadcastWave` gives WAV files a bext chunk. Its `description`, `author`
  and `reference` default to the Broadcast Wave strings of the preferences (`audio.broadcastDescription`,
  `audio.broadcastAuthor`, `audio.broadcastReference`, [recording.md](recording.md)) and are cut to their fields' 256,
  32 and 32 bytes between two UTF-8 characters (`broadcastNow`, shared with recording). The origination date and time
  are the export's, and the time reference is where the file starts plus the project's start time, in samples of the
  file's rate since midnight. Other formats refuse it. Tests: `tests/mixdown_tests.cpp`.
- **Marker chunk** (p. 1483). `markerChunk`, the ids of marker tracks, gives WAV files a cue chunk with a point at each
  of these tracks' markers that the file plays, in the file's sample frames, with the markers' names (or their numbers
  without one) and, for cycle markers, their lengths in an associated data list. A cycle marker is cut to the file. In
  an arranger chain's file a marker comes again with every step and repeat that plays it. Points beyond 32 bits, in RF64
  files, are left out. Other formats refuse it. As the tracks belong to a project, format presets don't have it.
- **iXML chunk** (pp. 1483-1484). `ixml` gives WAV and AIFF files an iXML chunk (`src/engine/audio/mixdownchunks.cpp`)
  with the project's name and frame rate, the author of the preferences (`audio.broadcastAuthor`), the sample rate, the
  bit depth, the time reference that a Broadcast Wave chunk would have, and a track per channel with its function:
  `LEFT` and `RIGHT` for stereo, or with `dualMono` `L-MIX` and `R-MIX`, and the speaker's name in other formats. With
  `tempo` it has the tempo and the time signature where the file starts, in the specification's ASWG object, which holds
  one of each: tempo changes within the file aren't in it.
- **After Export** (p. 1485). `afterExport` takes the files once all are written, on the command thread
  (`mixdown.finishExport`, which only export jobs may call, in `src/engine/document/mixdownresult.cpp`):
  `insertToPool` adds a clip per file to the pool, in the pool folder `poolFolder` or at its top; `createAudioTrack`
  also places the clips, on a new audio track per exported channel (per speaker with `split`), where each file starts, so
  the files of several cycle markers share their channel's track. The track has the file's `format` in the job's result,
  such as `7.1.4` or `1OA`, as several formats have as many channels (tested). Both are one undo step, which leaves the
  files. The files are used where they are, at their own sample rate. If another project was opened meanwhile the job
  fails, but keeps the files. `createNewProject`, for WAV and AIFF files, leaves the open project as it is and writes a
  project file next to the exported ones, called `name`, with these tracks and events and the starting project's tempo,
  signatures and project setup; it is refused for the project's own audio folder. The job's result has the ids of the
  `media`, `clips`, `tracks` and `events`, or the new file as `project`, and a queue's result has them per entry.
- **Update Display** (p. 1486). With `updateDisplay`, and always with `realTime`, the meters show the levels of the
  export while it renders: `Engine::readMeters` and `meter.get` read the private engine's meters in place of the live
  ones for the channels that it plays, and for the main mix and the loudness if it plays that. For the main mix the
  private engine measures the bus itself, as its file gets it: in the bus's format, whatever device ports it is
  connected to, and without the listen bus and its dim. What the render plays before the range (#2860, above)
  isn't measured: each meter starts, with an empty RMS window, at the sample where the range reaches it behind its
  path's latency (`LevelMeter::startAfter`), as the files do, and the strips' gain reductions there too
  (`ReductionMeter::startAfter`). Afterwards the meters show the live levels again, but the
  maxima (`peakMax`, `rmsMax`, `truePeakHold`) keep the export's, so that the clipping indicators still tell whether it
  clipped, until `meter.reset` or another project; `meter.resetOnStart` starts the main mix's over when playback starts
  ([metering.md](metering.md)).
- **Dither and normalizing.** `dither` adds TPDF dither (the built-in dither's core, `dsp::Dither`, without noise
  shaping) when writing 16 or 24 bits; its noise comes from a fixed seed, so the same export gives the same file.
  `normalize` scales each file so that its peak is that many dBFS (-60 to 0).
- **Channel modes** (p. 1483). `channelMode` defaults to `interleaved`, keeping every speaker in one file as before.
  `split` writes one mono file per speaker, with a suffix such as `-L`, `-R` or `-LFE`, using the exported channel's
  speaker order, including formats with the same channel count but different speakers. Each result names its original
  `channel` and its `speaker`. All files come from the same render pass. `mono` sums stereo at the project's stereo pan
  law's center gain; surround is the sum of all speakers, including LFE, divided by their count; of Ambisonics it is
  the first component (W) alone, the whole sound field without directions; mono stays unchanged.
  `leftRight` writes the left and right speakers alone into a stereo file, without folding in the other speakers. It
  refuses a mono source before starting a job or creating a folder. So does `interleaved` with more channels than a file
  of the format can have: 2 in MP3, 8 in FLAC and Ogg Vorbis. Modes apply after the selected render point and
  panner, before sample rate conversion, normalization and dither; split files are normalized individually. Naming
  conflicts, overwrite staging and cancellation cleanup apply to every resulting file. Quick export, render in place and
  freeze keep their interleaved defaults.
- **Naming schemes** (pp. 1486-1488). `namingScheme` names the files by `attributes` instead of `name`, or `name -
  <channel name>` for several channels, joined by `separator` (default ` - `): `name` (the export's `name`), `freeText`
  (its `text`, which only this attribute has), `cycleMarkerName` and `cycleMarkerId` (its number) of the cycle marker,
  `channelNumber` (the bus's position among the busses, or the track's among the tracks with a channel, from 1),
  `channelType` (the track's type, or `bus`), `channelName`, `projectName` and `counter`, which counts the channels from
  `counterStart` (default 1), running on through the export's ranges, padded with zeros to `digits` (default 1); all
  files of a channel, such as the speakers of a split export, share its number. Empty parts, such as an empty free text
  or a project without a name, are left out, and a scheme that gives no name is refused before a folder is made. A split
  file's speaker suffix, the extension and the unique-name numbers come after it, so the preview names the channel and a
  split file adds its suffix (`x_1-L`). `mixdown.namingPreview` takes `name`, `channels` and `namingScheme` and returns
  each channel's `{channel, name}`, without the extension, as the files will be called; it changes nothing; with
  `cycleMarkers` or `arrangerChains` it returns the names of every channel in the first range, then in the next. Saved export queue
  definitions keep their scheme.
- **Saved naming schemes** (p. 1487). `mixdown.namingSchemes` lists the user's schemes, each with `name`, `factory`
  (false) and `scheme`, in the form of `namingScheme`; `mixdown.saveNamingScheme` saves `{name, scheme}`, replacing the
  scheme of that name, as names are unique; `mixdown.removeNamingScheme` removes `{name}`. A scheme is checked as
  `namingScheme` is, so one without attributes, with an unknown attribute, with free text that has no text or with
  values out of range is refused; one that gives no name (a single empty free text) is saved, and refused when it is
  exported. The commands emit `mixdown.namingSchemesChanged` with the names, and change no project, history or job. As
  the file format presets, the schemes belong to the active profile, in `mixdown-naming-schemes.json` of the settings
  folder, and in memory without one; `file`, `readOnly` and `problems` are the preset libraries'
  ([profiles.md](profiles.md)). To use one, pass its `scheme` to `mixdown.export` as `namingScheme`.
- **Real-time export** (p. 1485). `realTime` renders as slowly as playback would: a block is ready when its last frame
  would have played, so an export takes at least as long as its range, the tail and the latency it skips, and the
  private plugins are in real-time mode instead of offline mode, for plugins that need time to settle. Their out-of-process
  blocks wait as long as an offline render's do, so a slow block is never written as a silent gap. With built-in
  processors the audio is that of an offline export. What is before the range renders in real time from 30 s before it,
  and as fast as it can before that (`realTimeDue` in `mixdown.cpp`): there plugins are in real-time mode but get their
  blocks faster than real time, so one that needs time to settle has only those 30 s for it, and its audio can differ
  from an offline export's and from playback's. Cancelling ends the wait at once. Quick export stays offline.
- **External effects and instruments** (p. 51). An export through one that isn't bypassed or inactive renders in real
  time through the audio device, with or without `realTime`, also a quick export (`external-hardware.md`).
- **Two passes per file.** As it renders, each file is written at 32-bit float, after the sample rate conversion, into a
  part file next to it (`<file>.part`), which measures its peak and where its last audible sample is. Then the part file
  is copied into the file's format, with the gain and the dither, and removed. A failed export removes its part files
  and the files it wrote. Converted outputs are staged until every file is complete; cancelling an overwrite export
  keeps the existing destination files.
- **`mixdown.quickExport`** (pp. 1478–1479) writes the main mix of the whole project into a WAV file at `path`, with
  24-bit samples at the project's rate, replacing an existing file. Its range is from the start of the first audio event
  or note to the end of the last (`transport.locate`'s `projectEnd`), of those that an editor's solo plays while one is
  on (#3073), and it renders up to 30 seconds more for the tail
  of the effects, which ends after the last sample that a 24-bit file doesn't hold as 0 (half a step). It runs
  `mixdown.export`'s private render as a job of its own (command version 2): it returns `{job}` at once, and the job's
  `result` is the file's absolute `path` and `frames`. The live graph, plugins and transport, playing or not, are left
  as they are. In arranger mode with a chain that has steps, the active chain is the range (p. 1478): the export plays it
  once from its first step to its last, and ends there without a tail. The steps' repeats count, their repeat modes
  don't (p. 1481), so a step that pauses or repeats forever plays its repeats and goes on. It is refused as
  `mixdown.export` is, and its job fails if a plugin that plays or still loads live can't be made for the render or
  fails during it; the error names the plugin and its channel. Every render fails too if a file it plays isn't read
  within 30 seconds, naming the file (#3193), or can't be opened, or can't be read to the length its header gives
  (#3195): the audio thread notes where it plays silence for such a file (`Playback::takeSilenced`), so only frames that
  the render plays count. Samplers and drum pads count too: a sample a note plays, through the sampler or a drum pad,
  that can't be opened, decoded or read to its length fails the render naming it (#3222), while one whose file was
  missing before the job plays silence and is named in `missingFiles`. Files that were missing before a job started
  play as silence, as they do live, since the project may be opened without them (p. 750); the job's result names
  them in `missingFiles`, and the project window says so. A job opens its files on threads of their own
  (`AudioEngine::openInRenderJob`), so that it can be cancelled, or give up after the same 30 seconds, while a disk
  doesn't answer. All 30 seconds of a tail are rendered: the processors' `tail()` could end it sooner, but instruments
  and samplers don't report their release in it.

## Saved export queue

The engine stores up to 20 ordered export definitions with the project (pp. 1490–1494), in the native metadata of its
DAWproject container. `mixdown.queueGet` returns `{entries}`; each entry has `settings`, using `mixdown.export`'s
parameters, and `projectSampleRate`, the rate in which its range's sample positions were captured. Adding requires an
explicit folder, name, channel list, and start and end or cycle markers or arranger chains, whose ranges are those at
the time of the export. The folder becomes absolute; omitted format, bit depth, output sample rate, channel mode,
conflict policy, dither, render point, tail and the format's own options get their current defaults. Enabled
Broadcast Wave metadata captures missing description, author and reference strings from the preferences. Later locator,
preference or project sample rate changes leave these saved definitions unchanged.

`mixdown.queueAdd` appends `{settings}`; `mixdown.queueUpdate` replaces the definition at its zero-based `index` with
`settings`; `mixdown.queueRemove` erases `index`; `mixdown.queueClear` removes all entries. Each returns `{entries}`.
Adding and updating check the range, formats and audio targets before changing anything, without needing a device,
creating a folder, writing files or starting jobs. The format schema and checks are shared with `mixdown.export`.
Changes mark the project modified and emit `mixdown.queueChanged` with `{entries}`, without creating musical undo steps
or rebuilding the audio graph. Identical updates and clearing an empty queue do neither. These commands cannot run
inside `history.transaction`. Reading the queue and its change event contain only queue definitions.

Old projects start with an empty queue. Malformed saved entries are ignored, keeping up to 20 valid definitions.
References to deleted channels stay in the queue when saving, loading or undoing unrelated edits, so a client can repair
them with Update. Updating rechecks those references.

`mixdown.queueExport` starts the saved queue as one cancellable job and returns `{job}`. All entries are checked against
the current project before starting, with no files written on a refused start. The job captures every entry and the
starting project audio; later edits, queue updates, clears and project changes do not change it. Saved start/end
positions are converted from each entry's `projectSampleRate` to the current project rate, preserving their time; an
out-of-range or collapsed range is refused. The output sample rate stays as saved.

Entries render serially through the same private renderer, conversion, channel modes, normalization and dither as
`mixdown.export`. The job's result is `{entries: [{index, files}]}`, with zero-based indices into the starting queue and
the usual export file results. `job.progress` reports overall progress as equal shares per entry. Its detail names the
entry's position, remaining entries and output name, followed by the renderer's phase or channel name. `job.get` and
`job.finished` expose the same job status as single exports.

Converted files stay staged until the entire queue is ready. `job.cancel` stops the queue, removes every entry's staging
and newly reserved output files, and keeps the saved definitions. A failure cleans up in the same way. Existing
overwrite destinations stay unchanged until publication; regular-file backups allow rollback if publication fails.
Directory and symlink destinations are refused. Unique naming reserves distinct files across entries and other writers;
an overwrite entry targeting a destination already used by the queue is refused, including native filename aliases,
rather than silently replacing another entry. Once final publication begins, the job finishes that commit without
further cancellation checks. Rendering changes neither the saved queue nor the project's revision, musical undo, live
graph or transport. After publication each entry's `afterExport` runs, in order: `insertToPool` and `createAudioTrack`
add an undo step for each entry that has them, whose result then also has the `media`, `clips`, `tracks` and `events`
ids; `createNewProject` leaves the open project as it is, and the entry's result has the new file as `project`.

## The settings of the last export

`mixdown.setLastExport` keeps `{settings}` with the project as those of its last export (#2927), and
`mixdown.lastExport` returns them as `{settings}`, or null. They are `mixdown.export`'s parameters with the defaults
captured as in a queue entry, but without the range, as the next export takes the current locators. The Export Audio
Mixdown dialog sets them for each export it starts and opens with them; an export by `mixdown.export` alone, or of the
queue, leaves them. They are stored next to the queue in the project, and a change marks the project modified without an
undo step. Channels, marker tracks and a pool folder that are gone are left out when they are read, not when they are
stored, so undoing their removal brings them back. Settings that can't be read count as none. A project made from a
template starts without any, as their folder and name are another project's.

## File format presets

`mixdown.formatPresets` lists user presets (reference manual pp. 1501–1502), each with `name`, `factory` (false) and
`settings`: `format`, `sampleRate`, `sampleFormat`, `channelMode`, optional `broadcastWave` strings, WAV compatibility
flags, FLAC compression, MP3 and Ogg Vorbis options, `tags` and `ixml`. The four core format fields are required. The
settings use the export command's schema and format checks, so incompatible bit depths, unsupported formats and metadata
that a format doesn't have are refused. A preset can be used without the UI by adding its settings to an export's name, folder, channels and range. It captures no
project references, processing options or paths.

`mixdown.saveFormatPreset` saves `{name, settings}`, replacing a preset with the same name; `mixdown.renameFormatPreset`
changes `{name, newName}` without replacing another preset; `mixdown.removeFormatPreset` removes `{name}`. These
commands emit `mixdown.formatPresetsChanged` with the user's preset names. They change no project, revision, undo
history, graph or job. The existing versioned preset store keeps them in `mixdown-format-presets.json` in the active
profile, or only in memory without a settings folder and with factory settings. Profile duplication, switching, import
and export include this file. Unreadable preset entries are reported in `problems` and preserved in the file; `file` and
`readOnly` describe the store as other preset libraries do.

## In the UI

- **File > Export > Audio Mixdown...** (`file.exportMixdown`) opens `resources/ui/export-mixdown.rml`. Its Lua lists the
  output busses and the channels of the audio, instrument, rack instrument, group and effect tracks and of the folder
  tracks with a group channel as checkboxes, in track order, with the main mix checked;
  the name (the project file's name, or Mixdown), the path (the project's folder, or the home folder, with `Mixdown` in
  it, as the reference's Mixdown folder, p. 1482), the file type, sample rate (the project's), bit depth (24 bits),
  Dither (only for 16 and 24 bits, which the engine dithers), and Normalize with the peak. Start and End show the range,
  initially the locators', in the project's primary time format (p. 69), and take positions typed in it; Use Locators
  reads the current locators again. The dialog converts them with `gnubase.ui.formatPosition{samples, project}` and
  `gnubase.ui.parsePosition{text, project}` (`ui/timeformat.h`, with the engine's tempo and signature maps), `project`
  being what it keeps of `project.get` for that, and follows changes of the format, tempo, signatures and sample rate
  while it is open. It exports the samples it was given as long as the text isn't edited, so locators that the format
  rounds stay exact. An empty or inverted range says that the locators define it. Export Audio sends
  `mixdown.export` with the checked channels and displayed range. Normally the dialog closes once accepted; Keep Dialog
  Open leaves it available for the next export (p. 1485), with Export Audio disabled until the job finishes, fails or is
  cancelled. A refused export keeps the settings and shows its reason. The render progress appears in a separate,
  nonmodal dialog with Cancel; editing stays available.
- **The last export's settings.** After an export the dialog opens with its settings (see above): the channels, name,
  path, file type and its options, Effects, After Export and Real Time Export, with the current locators as the range.
  With Auto Update Name the name is the next one. If all its channels are gone the main mix is checked.
- **File locations** (pp. 1481–1482). The Path field's browse button opens a native folder chooser through
  `gnubase.ui.chooseMixdownFolder()`, a Lua helper in the calling document's window. Cancelling leaves the path
  unchanged, and an error appears in the dialog. Recent Paths lists previously browsed folders, newest first, without
  duplicates or the default Mixdown folder. The user setting `ui.mixdownRecentPaths` persists these paths across
  projects and restarts; Clear removes them. Selecting a recent path changes the destination without rearranging an open
  selector. Open Destination Folder uses `gnubase.ui.openFolder{path = folder}` to open only an existing directory
  through the operating system. A file, missing path or inaccessible destination instead shows its reason in the dialog
  without invoking the OS opener, including paths restored from queued jobs. A chooser whose dialog has closed cannot
  change a newly opened project's dialog.
- **Channel search** (p. 1480) filters the cached channel names without changing which channels are checked. Clearing
  the search restores the full list, including any missing channel references of a saved job. Searching and changing
  locations read no full project state.
- **Export as** (p. 1483) selects `mixdown.export`'s `channelMode`: Interleaved (the default) keeps the output's mono,
  stereo or surround format; Split Channels writes a mono file per speaker; Mono Downmix writes one mono file; L/R
  Channels from Surround writes only the left and right speakers into a stereo file. The choice applies to every checked
  channel and every offered file type, through the same engine command as MCP and Lua. If a checked output has no left
  and right speakers, exporting L/R keeps the dialog open with the engine's reason, without starting a job or creating
  the destination folder; changing the mode keeps the other fields ready for another export. Cancel starts no export
  and keeps no settings. The bit-depth handler is attached after the controls are created, so
  populating its choices cannot call it before Dither exists.
- **Export Queue** (pp. 1490–1494) expands a section below the settings. Add to Queue validates and saves the displayed
  settings and explicit range through `mixdown.queueAdd`. The list shows numbered jobs; Expand All shows their path,
  file format, rate, bit depth, channel mode, channel count, saved range in the project's time format and render point,
  and Collapse All hides these details. Selecting a job restores its settings, converting its range to the current project's sample rate.
  Settings not yet editable here, including render point, tail, conflict policy and Broadcast Wave metadata, survive
  Update Job. Missing channels remain checked and identified so an update cannot silently discard them. Edits highlight
  Update Job, which changes only the selected definition. Remove Job and Remove All use the corresponding queue
  commands; Add is disabled at 20 jobs and Start Queue Export for an empty queue. The section starts collapsed, and the
  dialog scrolls when expanded to fit smaller windows. Queue events refresh only the bounded definitions; changing
  fields never reads the full project. Closing the dialog starts no job and keeps the project-saved queue.
- **File Format Presets and Options** expands a section below the settings. Save Preset captures the file type, rate,
  bit depth, channel mode and enabled Broadcast Wave strings under Preset Name. Selecting a preset restores those
  fields, keeping the name, folder, channels, range, dither, normalization and conflict policy. Custom output rates are
  retained. Changing file settings selects Custom Settings; Rename uses Preset Name to rename the selected preset, and
  Remove Preset deletes it. Preset events refresh only their definitions. The section starts collapsed and scrolls with
  the dialog on smaller windows.
- **WAV and FLAC Options** in File Format Presets and Options offers Don't Use Wave Extensible Format and Don't Use
  RF64-Compliant File Format for WAV, and Compression Level (0–8, initially 5) for FLAC. Other file types disable these
  controls and omit their parameters. Selecting a preset or queued job restores its options, with defaults for older
  definitions; edits select Custom Settings. Queue updates preserve the displayed options, and changing the file type
  removes options that no longer apply. The section scrolls with the dialog on smaller windows.
- **Marker and iXML chunks** (pp. 1483-1484) in the same section: Insert Marker Chunk lists the project's marker tracks,
  all checked at first, for WAV files, and Insert iXML Chunk offers Insert Tempo Definition and Define Stereo as Dual
  Mono for WAV and AIFF files. Presets keep the iXML options.
- **After Export** (p. 1485) offers Do Nothing, Create New Project, Create Audio Track and Insert to Pool, and Pool
  Folder lists the pool's folders for the last two. The new project opens through the File menu's open path, which asks
  about unsaved changes first, also when the dialog closed meanwhile; of a queue's several new projects the first opens.
- **Update Display** (p. 1486) is next to Real Time Export, which switches it on.
- **Sync Selection to Channel/Track Selection** (p. 1480) lists only the channels selected in the mixers and those of
  the tracks selected in the project window, and follows both selections while the dialog is open. As the search, which
  narrows the list further, it leaves the checks as they are.
- **MP3 and Ogg Vorbis Options** in the same section: Bit Rate (initially 128 kBit/s) and High-Quality Mode for MP3,
  Quality for Ogg Vorbis, and Insert Tags with the Title, Artist, Album, Year, Genre, Track and Comment fields for both.
  Bit Depth and Dither are disabled for them. MP3 offers sample rates up to 48 kHz, a higher one changes to 44.1 or 48
  kHz, and High-Quality Mode disables the choice and shows the rate that the file will get. A bit rate that the sample rate doesn't have shows the engine's reason.
  The queue's details show the bit rate or quality instead of the bit depth. Presets and queued jobs restore all of it.
- **Broadcast Wave** (p. 1496) enables the engine's existing WAV metadata. Description, Author and Reference initially
  show their preferences, read through `settings.get`; edits affect this export and queued jobs without changing the
  preferences. Other file types disable these controls and omit the chunk. Selecting a saved job restores its strings.
  Name Conflicts offers Always Ask, Unique File Names and Overwrite Existing Files, using the engine's conflict
  policy; presets leave this choice alone. With Always Ask, Export Audio and Start Queue Export first look for files
  that exist (`mixdown.conflicts`): the dialog names them and offers Overwrite and Create Unique Names, and a change of
  the settings or of the queue takes the question back.
- **Export Range and Effects** (pp. 1480-1484). Export Range chooses Locators (Start and End), Cycle Markers or
  Arranger Chains, and lists the project's cycle markers, with their marker track if there are several, or its chains
  as checkboxes; Start, End and Use Locators are disabled then. Effects offers Inserts and Strip, Disabled (Dry), +
  Groups/Sends and + Master/Groups/Sends for the checked channels. Saved jobs keep and restore both; a marker or chain
  that is gone stays listed and checked, as a missing channel does. The lists are read when the dialog opens.
- **Naming scheme and Real Time Export.** Set up Naming Scheme expands a section (reference manual pp. 1486-1488) with
  Use Naming Scheme, an attribute selector with Add Attribute, a Free Text field for the Free Text attribute, the
  Result list with Remove Last and Clear, the Separator, Counter Start and Digits, and a Preview of the checked
  channels' file names from `mixdown.namingPreview`, asked for only while a scheme is in use. Export and Add to Queue
  send the scheme as `namingScheme`; selecting a saved job restores it, or clears it for a job without one. Real Time
  Export, next to Keep Dialog Open, sends `realTime`, restored from saved jobs the same way. The section starts
  collapsed.
- **Saved naming schemes.** The naming panel starts with a Scheme selector (Custom Scheme, or a saved scheme), a Scheme
  Name field with Save Scheme and Delete Scheme. Save Scheme saves the attributes, separator, counter start and digits
  as they are built, under the name, whether or not Use Naming Scheme is checked; an empty scheme shows why it isn't
  saved. Choosing a scheme loads it into the panel and checks Use Naming Scheme; the selector doesn't follow later edits
  of the panel. Delete Scheme removes the chosen one. Schemes saved elsewhere appear through
  `mixdown.namingSchemesChanged`.
- **Name and path options** (pp. 1481-1482). Set to Project Name puts the name of the project file, or of the project
  when it has no file, in the Name field. Auto Update Name numbers the name (`Mixdown_01`, or the number it has) and
  counts up by one after every export the dialog starts, as the reference does; a name without a number (after Set to
  Project Name, or a typed one) is exported as it is and followed by `_01`. The next numbered name and the option are
  remembered per project (its file, else its name) while GNUbase runs, also when the dialog closes after the export
  (Keep Dialog Open off): the next dialog starts with that name and the option checked. An export without the option
  forgets them. Use Project Mixdown Folder sets the path to the `Mixdown` folder in the project file's folder, and Use
  Project Audio Folder to the project's media folder (`project.location`'s `mediaFolder`, which holds the imported
  audio); a project that has no file yet shows that it must be saved first. Neither is added to Recent Paths.
- **Start Queue Export** calls `mixdown.queueExport` and closes the settings dialog once accepted. The shared render
  progress shows the current phase/channel and remaining job count from the engine, with Cancel for the entire queue. An
  elapsed-time estimate uses overall job progress, initially showing that it is estimating, then remaining seconds and
  finally the publication phase. Cancelling removes staged output through the engine and keeps every saved job.
- **File > Export > Quick Audio Export...** (`file.quickExport`) asks for a WAV file in the OS's file dialog, adds
  `.wav` to a name without an extension, and sends `mixdown.quickExport`. Its render progress appears as the Export
  Audio Mixdown's does, with Cancel. A refused or failed export shows why in the project error dialog
  (`project-error.rml`); a finished one opens the file's folder with the OS, as the reference does (p. 1479).

## Not yet

- 8-bit files.
- Tempo changes within a file in its iXML chunk.
- AIFF files with 32- and 64-bit float samples (p. 1497).

Empty output names are refused by both `mixdown.export` and `track.renderInPlace`. The export dialog asks for a name
before sending an empty Name field. Command tests cover both refusals, and the dialog test keeps the dialog open until a
name is entered.

## API result and tests

`mixdown.export` is command version 2: it keeps its name and parameters, and returns `{job}` instead of `{files}`. The
job's completed `result` has the same `{files}` shape as the former synchronous result. `mixdown.quickExport` is version
2 as well: its job's `result` is the `{path, frames}` it returned before. Lua and MCP callers use `job.get` or
`job.finished` to obtain it, and `job.cancel` to stop the job.

`tests/mixdown_tests.cpp` checks formats, render points, naming, conversion and cleanup through the job result, and that
MIDI played into the live engine with `midi.inject` stays out of an export, and that a bus fader's gain is there from
the first frame. `tests/arranger_tests.cpp` compares exports, a queued one, a freeze, a render in place, the project
preview and a quick export in arranger mode with the audio they should have, sample by sample.
`tests/renderinplace_tests.cpp` also checks that a second client can edit and remove an exported track while the job is
held, without changing its audio, and that exports take no track locks. `tests/mixdown_ui_tests.cpp` drives the real
export dialog, the render progress and Cancel through the automation API.

The range cases in `tests/mixdown_tests.cpp` compare each cycle marker's file with an export of the same start and end,
check an arranger chain's samples step by step, and that cancelling in a later range leaves no file. The Effects case
compares both complete signal paths with exports of the main mix while the other channel is muted, with and without the
bus's settings and automation, also for an effect channel with a sender and for a side-chain source and the channel it
keys; the conflict cases check `mixdown.conflicts`, `ask` and the queue's answer. In
`tests/mixdown_ui_tests.cpp` a small-window case exports cycle markers with Effects and restores both from the queue,
and another answers Always Ask each way.

The solo case (#3073) exports a track with Solo Editor and with Solo Instrument on, as a locator range, a cycle marker
and an arranger chain with every `processing`, also from the queue with the editor closed while it renders, and compares
each file with the same export with the silenced events or notes muted instead. A second case has two instrument tracks
with Solo Editor on the second one's part: the first one's files are silent in all of these exports, also when it is
frozen. A third checks the range of a quick export with Solo Editor on.

The metadata cases in `tests/mixdown_tests.cpp` parse the written cue, list and iXML chunks: markers at another sample
rate, cut to the file, in cycle marker and arranger chain files, and the iXML fields in WAV and AIFF files. The After
Export cases check the clips, tracks and events with undo, a pool folder, ranges, split files and the queue, that
nothing is inserted into a project opened meanwhile, and that the new project plays the exported audio at the same
tempo and leaves the open one saved. The Update Display cases read the meters from the job's progress hook, on the job's
thread, so they don't depend on timing: the main mix's levels are its file's, also with a main mix on other device ports,
in 5.1 and while a channel listens, without what plays before the range, also behind limiters, a VCA fader's are those
of its own channels in the export, and Reset on Start clears its maxima. Another case compares exports of a channel with
a split slot, with a track above it left out, with those of the project without that track. In `tests/mixdown_ui_tests.cpp` cases set all of these in the dialog, restore them from the queue, open the
new project after the question about unsaved changes, and filter the channels by the track list's and a mixer's
selection.

The tail cases (#2860) in `tests/mixdown_tests.cpp` compare a range, given or from the locators, with playback and with
the same frames of an export from the project's start, sample by sample: an echo through an insert and a send with strip
and master sections, a release and a held note, a generator's echo on a channel without events, a sampler's free-running
LFO, a path with latency, split files of several channels and a real-time export of a range in the first second. They
also check a muted event, arranger mode, and cancelling a real-time export before its range, in the part that renders as
fast as it can and in the paced one. The switch-over 30 s before the range is checked in the pacing's arithmetic
(`realTimeDue`) alone; no test renders those 30 s in real time. `tests/queuerender_tests.cpp`
checks a queued range, and `tests/renderinplace_tests.cpp` that render in place leaves the tail out.

The cases of #3193 hold the reads of a file on a fake disk (`Engine::setOpenFile`): a render, an export and a freeze
fail with the file's name and leave no files, a waiting export can be cancelled, neither opens a file again on that disk
before the job ends, and an export whose disk answers late has every frame. Those of #3195 have a file whose reads
fail, that ends early, that can't be opened or whose opening hangs, and one that was missing from the start. Those of
#3222 have a sampler track and a drum pad whose file is damaged or ends early: their exports fail naming the file and
leave no files, a sampler whose file is missing is done and names it in `missingFiles`, and damaged samples that no
note in the range plays don't fail an export; `tests/sampler_tests.cpp` checks the sample loader's states and that a
failed read is read again once the file is good. #3228's case stops a streamer with several streams whose reads are
counted and held, and checks that it stops before a stream's eight blocks are filled; `tests/streaming_tests.cpp`
also checks what a stream tells about lost frames, also when it is resampled or warped, and
`tests/projectfiles_tests.cpp` the message about missing files.

The naming scheme cases in `tests/mixdown_tests.cpp` compare the preview with the exported files for every attribute,
the counter's start and padding, characters that file systems refuse, empty parts and busses, and check what a scheme
may not be before a folder is made. The real-time cases check that an export takes at least as long as its range and
writes the audio of an offline one, that a plugin whose blocks are later than the real-time deadline still gives that audio, that cancelling it ends it, and, in `tests/renderinplace_tests.cpp`, that its plugins
are activated and process in real-time mode. A small-window case in `tests/mixdown_ui_tests.cpp` builds a scheme in the
dialog, checks its preview, saves and restores it with Real Time Export in the queue and exports the named file.

The saved scheme cases in `tests/mixdown_tests.cpp` check saving, replacing, removing and refusing schemes without
touching the project, a saved scheme naming the files as the preview does, and persistence across restarts with a
profile switch. In `tests/mixdown_ui_tests.cpp`, small-window cases save, load and delete a scheme in the dialog, follow
one saved elsewhere, and check Set to Project Name, both folder shortcuts, their refusal without a project file and Auto
Update Name through two exports of a kept dialog and through an export that closes the dialog.

`tests/exportqueue_tests.cpp` checks captured defaults and range rates, the 20-entry limit, ordered add/update/remove
and clear, atomic rejection of invalid settings and audio targets, save/load, old and malformed data, missing channel
references, dirty revisions, no-op updates, bounded change events and survival across unrelated undo. It also checks
that queue changes leave the audio graph unchanged and cannot join musical history transactions.

`tests/queuerender_tests.cpp` compares serial queue results with individual exports in different formats and channel
modes, checks monotonic overall progress and stable snapshots during edits, and verifies cancellation before and after
the first entry. Failure tests cover later-entry I/O errors, unsafe publication targets and duplicate overwrite names,
with no staging left behind and existing files preserved. Other cases cover preflight of stale references, queue-wide
unique names and sample-rate changes, including overflowing and collapsed ranges.

The Export as cases in `tests/mixdown_ui_tests.cpp` check all four choices, the default, Cancel and reopening, and
compare the exported files and samples with the corresponding engine exports on mono, stereo and 5.1 outputs. They cover
WAV, AIFF and FLAC, rate conversion, multiple selected channels split into mono files, dither and individual
normalization, and correction of a refused mono-to-L/R export without losing the other fields. A dialog image is written
to the test output for layout inspection. A log regression checks that loading the dialog does not call the bit-depth
handler before Dither exists and that changing the bit depth still updates Dither.

The channel mode tests in `tests/mixdown_tests.cpp` compare split and L/R files with the corresponding interleaved
samples, covering mono, stereo, LRS+LFE, 5.1 and 7.1, multiple channels in one pass, the stereo panner and every render
point. Mono tests cover every stereo pan law and surround averaging including LFE. Other tests cover conversion and
individual normalization in WAV, AIFF and FLAC, deterministic dither, unique names, cancellation cleanup and
preservation of existing files during a cancelled overwrite, and rejection of L/R from mono before a folder is created.

`tests/renderinplace_tests.cpp` checks that a group export instantiates its upstream plugin without unrelated slots,
that a private plugin failure fails freeze and render in place without changing history or leaving tracks locked, that
an export with a live plugin still loading fails without its private one, naming the plugin and its channel, that
mixdown, freeze and render in place fail without a file, history change or lock when a plugin fails during the render
(also when its host process crashes in it, and not when the plugin is bypassed),
that the private plugins are activated offline and process only offline blocks, and that a held render refuses changes
of the root key, pan law, tempo and sample rate.

The queue UI cases in `tests/mixdown_ui_tests.cpp` run in 1024×600 and 1024×684 windows. They add jobs with different
formats, channel modes and ranges; restore, update and remove selected jobs; save and reload the project; expand and
collapse details; and clear the queue. Other cases verify the 20-job limit, validation without output, external queue
changes, sample-rate changes, custom output rates, missing channel repair and preservation of advanced settings. A
command hook checks that field edits make no full project reads. A held queue job and an advanced UI clock check the
estimate and cancellation without fixed waits, and a completed queue verifies both saved formats and ranges in the
written audio. A log check covers balanced dialog markup and Lua errors.

The file-format preset cases in `tests/mixdown_tests.cpp` check validation, replacement, renaming, removal, persistence
across projects and restarts, profile inclusion and isolation from project state and jobs. The small-window cases in
`tests/mixdown_ui_tests.cpp` save and recall a preset, keep unrelated settings, restart, rename and remove it, follow an
external preset change, restore Broadcast Wave strings from the queue, and verify metadata and overwrite behavior in the
audio file. They use native text fields and selectors without value-field drag timing dependencies and run in Debug and
Release.

The general-option cases in `tests/mixdown_ui_tests.cpp` exercise the native folder chooser, cancellation and errors,
recent-path ordering, deduplication, default-folder exclusion, persistence and clearing, opening the displayed folder,
and a stale chooser after a project reset, in 1024×600 and 1024×684 windows. Queued-job destinations naming files and
missing folders never reach the OS opener and explain why; an existing folder opens and clears the error. The chooser is
absent from the Key Commands list. A held export checks Keep Dialog Open, progress cancellation and another export from
the retained settings. Channel search preserves visible and hidden selections, including when adding a queued job, and
makes no full project reads. These cases run in Debug and Release.

The WAV compatibility and FLAC compression cases in `tests/mixdown_tests.cpp` inspect integer and float multichannel WAV
format tags, compare decoded samples, exercise the WAV size limit with cleanup and preservation of overwritten files,
and compare low/high FLAC compression sizes and decoded audio. They validate format-specific options and ranges,
round-trip presets and saved queue definitions, and execute a mixed-format serial queue. `tests/exportqueue_tests.cpp`
checks captured WAV defaults. Separate small-window cases in `tests/mixdown_ui_tests.cpp` test the WAV and FLAC views,
including disabled controls, preset recall, Custom Settings, queued definitions, switching file types and exported FLAC
audio, in Debug and Release.

The MP3 and Ogg Vorbis cases (#2412) in `tests/audiofile_tests.cpp` read files back and compare them with the signal and
its exact length, and check bit rate, quality and tags in the file. Those in `tests/mixdown_tests.cpp` compare exports
with the WAV export, check the speaker order of a 5.1 Ogg Vorbis file, that After Export plays Ogg Vorbis files of
twelve formats on the speakers they were exported from (#3117), and that unsuitable settings are refused before a folder
is made. The one in `tests/mixdown_ui_tests.cpp` sets the options in the dialog, a preset and queued jobs, and exports.
