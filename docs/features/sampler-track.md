# Sampler tracks

Sampler tracks (#180, reference manual pp. 143-144, 710-738) play a sample from the pool chromatically via MIDI.

## In the engine

A sampler track is an instrument track whose channel plays the built-in **sampler** instrument
(`processors::Sampler`, `src/engine/processors/sampler.h`), with the pool clip it plays in the channel's `sample`
(0 for none). MIDI parts, recording, monitoring, the mixer and automation work on it as on any instrument track. The
sampler is a GNUbase processor and runs inside the engine (architecture rule 3).

| Command | What it does | Reference |
|---|---|---|
| `sampler.create` | A new sampler track with a pool clip (`clip`), an audio event's clip (`event`) or an audio file (`path`), which goes into the pool as a clip in the same undo step, into the pool folder Sampler Tracks, made when the first file comes (p. 710), from `start` to `end` in clip frames (default: the event's section or the whole clip), or empty without any; named `name`, or Sampler 01, Sampler 02 and so on, the first number no track's name has; placed and routed with `parent`, `index` and `output` as `track.add` does, and taking its MIDI from `midiInput` as `channel.set`'s (`all`, the default, `chordPads`, `none` or a MIDI input port's `midi.portSettings` key; the Add Track dialog's Input Routing, pp. 144, 348), with the Event Type `eventType` as `track.set`'s | pp. 143-144, 710-711 |
| `sampler.load` | Loads another sample, the same way, into a sampler track while it plays (hot swap). Its settings go back to their defaults, or with `keepSettings` (Lock Parameter Settings) only those of the sample: root key, start, end, the fades, loop start, end and crossfade, the sample's tempo and its slice markers, which a transient Slice mode finds again for the new sample | pp. 710, 715-716 |
| `sampler.switchSettings` | Switch between A/B Settings: the sampler plays its other settings, all its parameter values, and keeps the ones it played for the next switch; B starts as a copy of A, and the channel's `settingsB` tells which play (its `otherParameters` are the others, null before the first switch). Loading a sample goes back to A with `otherParameters` null, unless `keepSettings` keeps what isn't the sample's in both | p. 713 |
| `sampler.normalize` | Sets the Sample gain so that the highest peak between start and end (of the trimmed sample) reaches `level` dBFS (default 0); refused for a silent sample or a missing file | pp. 715, 735 |
| `sampler.trim` | Trim Sample: the sampler plays only the part from `start` to `end` of its sample (shares of it as Start and End are, counted from its end with Reverse; default Start and End); with `full`, Revert to Full Sample plays the whole file again. Start, End and the loop's ends stay where they are in the file, within the new sample, and the fades and the loop crossfade keep their lengths, in A and B. The part is the parameters Trim start and Trim end, shares of the file, which a new sample resets; refused in Slice playback mode | p. 715 |
| `sampler.slicePhrase` | Drag MIDI Phrase to Project: in Slice playback mode, a MIDI part on `target` (a MIDI or instrument track, default the sampler track) from `position` (ticks, default the cursor) with a note per slice as the Slice mode cuts them, at full velocity, on its key from the root key up, as long as the slice plays at the sample's own rate at the project's tempo there, so it plays the sample from Start to End as it is; slices above key 127 or shorter than a tick get no note | pp. 720, 735-736 |
| `sampler.envelope` | Sets the nodes of the pitch, filter or amp envelope: `envelope`, `nodes` (up to 512 with a `time` in seconds, 0 to 100 and not decreasing, and a `level`, 0 to 1) and the `sustain` node's index (default: kept). The amp envelope needs four nodes at least, whose first four are its attack, sustain and release nodes: the first at time 0 and level 0, the second at level 1, the fourth at level 0, and their times and the third's level set Attack, Decay, Release and Sustain (p. 726), a stage of at most 10 s. The nodes are the instrument's parameters, so they are part of the A/B settings | pp. 722-727 |
| `sampler.slices` | Sets how the sampler slices its sample (p. 720): the Slice mode `equal`, `grid`, `manual`, `transient` or `transientGrid`, the equal mode's `slices`, the sample's `tempo` in BPM and `grid` note value that grid mode cuts by, and the `markers` of the manual mode, shares of the sample from 0 to 1, counted from its end with Reverse as Start and End are; the positions between the markers make the slices, up to 128. In the transient modes the markers are found where the sample's transients are, with the `threshold` (dBFS), `minLength` (ms) and, for `transientGrid`, `gridCatch` (percent of the grid note value) the transient modes' parameters hold; `detect` finds them again, e.g. after Start, End or Reverse changed, and `markers` given with them are the user's edit. The slice playback and `sampler.slicePhrase` follow them | pp. 714, 720 |
| `sampler.warp` | Warp (p. 718): plays the sample time-stretched; with `sync` the stretch follows the project tempo, `tempo` being the sample's own tempo in BPM (10 to 300), instead of `speed`, a percentage of the sample's own rate (12.5 to 400). The stretch ratio is the sample's tempo over the project's with `sync`, else the inverse of `speed`, clamped to the stretcher's range of 0.1 to 10. `mode` is the warp mode, `music`, `solo`, `spectral` (the default), `spectralHd` or `spectralVocal`, and `formant` shifts the formants by -24 to 24 semitones in every mode but `music` | pp. 718-719 |
| `sampler.zeroCrossings` | A query for Snap to Zero Crossing: moves `positions`, shares of the sample as Start and End are (counted from its end with Reverse), each to the nearest frame within 50 ms where the sum of its channels changes sign, the frame of the two there that is nearer to zero; a position without one near stays | p. 713 |
| `sampler.undo`, `sampler.redo` | The sampler panel's own edit history (p. 730): undoes or redoes the last step, or `steps` of them, if they all changed only the sample or settings of the sampler track `track` (its channel's `sample`, parameters, `settingsB` and the pool's folders, files and clips a load adds, the step's `sampler` and `samplerTrack` in `history.get`) and are among the last 20 steps of the history; refuses otherwise, e.g. at a step of the mixer, an event, another track's name or another sampler track's settings, so that the panel never undoes what it doesn't show. Returns the history's `position` | p. 730 |

Each but the queries and `sampler.undo` and `sampler.redo`, which move the history's position instead of making a step,
is one undo step and emits `channel.changed`, but `sampler.slicePhrase` `midiPart.added` and `note.added` instead;
`sampler.create` also `track.added`, and with a file `media.added`, `clip.added`, `clip.changed` and, for the first one,
`poolFolder.added`. Another instrument (`channel.set`, or a track preset's in `track.loadPreset`) drops the sample and
the B settings. A preset's settings are A: `track.savePreset` saves the settings that play as A without the others, so
`track.loadPreset` and `track.addFromPreset` give a sampler A alone. A sampler's clip counts as used in the pool
(`pool.get`, `pool.removeUnused`, `clip.remove` refuses it, `media.removeMissing` empties the sampler) and in a backup
(`project.backup`, p. 710: its `removeUnused` keeps it, and `minimize` copies a file that a sampler plays whole, as
Start, End and the loop are shares of it). Imported and exported tracks (`track.import`, `track.export`) and track
presets (`track.savePreset`, with the sample's file in the preset, and `track.loadPreset`) take their sample along,
whose clip goes into the pool folder Sampler Tracks when the project hasn't the same one yet, as the drum pads' go into
Drum Machine ([drum-track.md](drum-track.md)). The sample and both A/B settings are saved with the channel in
`gnubase.json`; a clip that isn't in the pool when the project loads is dropped.

The sampler's settings are its parameters (`processor.list`, `parameter.set`, automatable like any instrument's):

| Section | Parameters | Reference |
|---|---|---|
| Keyboard | Root key (default 60), Key low and Key high (the key range), Pitchbend range (0-24 semitones) | pp. 713, 730, 733-734 |
| Pitch | Fixed pitch, Octave, Coarse (semitones), Fine (cents), Glide (ms, 0: off), Fingered, the pitch envelope's
  amount (semitones), mode and velocity, and the pitch LFO's source and depth (semitones) | pp. 714, 721, 724-725, 729 |
| Playback | Start, End, Loop start and Loop end (shares of the sample, 0 to 1), Fade in, Fade out and Loop crossfade (lengths, shares of the sample too), Loop mode (No loop, Continuous, Alternate, Once, Until release, Alternate until release), Reverse, One shot, Playback mode (Normal or Slice), Slice mode (Equal, Grid, Manual, Transient, Transient + Grid), Slices, Sample tempo (BPM) and Grid (a note value), Slice threshold (dBFS), Slice min length (ms) and Slice grid catch (%), Slice fade in and Slice fade out (ms), Quality (Standard, High, Best, Extreme, Vintage), Turntable (33, 45, 78 rpm), Warp, Warp mode (Music, Solo, Spectral, Spectral HD, Spectral Vocal), Sync, Original tempo (BPM), Speed (%) and Formant (st), Monophonic, Legato, Sample gain | pp. 714-720, 732 |
| Filter | Filter on, type (low pass, high pass, band pass: 12 dB/oct), Cutoff, Resonance, Drive, Cutoff key follow,
  the filter envelope's amount (semitones), mode and velocity, and the filter LFO's source and depth (semitones) | pp. 721-725, 729 |
| Amp | Volume, Pan, the amp envelope's Attack, Decay, Sustain, Release (its attack, sustain and release nodes, p. 726),
  mode and velocity, and the volume and pan LFOs' source and depth (dB, -1 to 1) | pp. 722, 729 |
| LFO | Each of the two LFOs: waveform (sine, triangle, saw, pulse, ramp, log, S&H 1, S&H 2), Shape, Frequency (Hz),
  Sync (off or tempo + retrigger), Note, Phase, Random phase, Retrigger (off, first note, each note) and Modulation
  wheel | pp. 728-729 |
| Envelopes | Each of the three envelopes' node count, sustain node and up to 512 nodes' time (s) and level (0 to 1), as
  parameters with ids from 1024 on, in strides of one per envelope (pitch, filter, amp) | pp. 722-727 |

The sample loader keeps why a file has no sample, or not all of it: its file is missing, or it couldn't be opened or
read to the length its header gives (#3222), and reads it again once its file changes if that read failed. Offline
renders fail naming such a file for a sampler or drum pad they play, while a sample missing from the start plays as
silence and the job names it in `missingFiles`; playback on a device plays silence as before.

How it plays:

- A note plays the sample from Start to End, transposed by its distance from the root key (none with Fixed pitch),
  plus the tuning and the pitch bend, and at the sample's own rate whatever the project's. Catmull-Rom interpolation
  reads between frames, so a note on the root key plays the sample unchanged.
- Positions are shares of the sample, so they stay where they are when the sample's file changes rate. Reverse plays
  the sample backwards, with every position counted from its end.
- The loop modes follow p. 714: Once plays the loop once more, then on to the end; the Until release modes stop
  looping when the key goes up and play on to the end. One shot plays from start to end, ignoring loops and
  note-offs. A loop shorter than a step (a short loop octaves up) still loops: the position wraps, or reflects, by
  the remainder of the loop's length.
- The fades (p. 717) belong to the range from Start to End: Fade in rises from 0 at Start over its length, Fade out
  falls to 0 at End, both straight lines and counted in the sample's positions, so a loop inside a fade plays faded.
  They don't fade slices, which have fades of their own (below). Loop crossfade blends a loop's last frames into those
  just before its start while the loop wraps (Continuous, Once before its round, Until release while the key is held),
  so the wrap goes on with what it faded into; it is no longer than the loop and than what lies between Start and the
  loop's start. Alternating loops don't crossfade.
- Glide (p. 721) bends a new note's pitch from the note before to its own in the glide time, linearly in semitones:
  from the key of the note played last, also while that still glides, or from the one started last once nothing
  sounds. With Fingered only a note played while another is held glides, from the latest held; going back to a held
  key in monophonic mode glides too. Slices and Fixed pitch don't glide; the filter's key follow follows the glide.
- Quality (p. 718, #1122) is how a voice reads between the sample's frames. Standard is the Catmull-Rom above. High,
  Best and Extreme read through a windowed sinc (Blackman) of 8, 16 and 32 frames, low-passed at the sample's Nyquist
  frequency divided by how much faster than its rate the voice plays, so that playing it higher doesn't alias; a frame
  read at its own rate comes out unchanged in Standard, High, Best and Extreme. Vintage plays the sample as an early
  sampler held it: 12 bits at 26 040 Hz, without interpolation, so its artifacts move with the pitch. Turntable
  (Vintage only) is the speed a 33 1/3 rpm record was sampled at to fit the sampler's memory: 45 and 78 rpm leave 1.35
  and 2.34 times fewer frames of the sound. All of them are a function of the position alone, so rendering stays
  deterministic. Quality and Turntable are only available while Warp is off (p. 718); while Warp is on, the engine
  transposes the stretched sample with Standard and ignores Turntable.
- Warp (p. 718, #1122) plays the sample time-stretched: it goes through the time-stretch engine's offline mode
  (`dsp::stretch`) when the warp settings or the project tempo where the transport is change, and the voices read the
  stretched sample, so transposing a note resamples it as usual and the pitch stays the sample's. With Sync the stretch
  follows the project tempo, the sample's Original tempo over the project tempo, so a sample that is N beats long still
  fills N beats at another tempo; without Sync, Speed sets the playback rate (100% as it is, 50% twice as long). The
  ratio is clamped to the stretcher's range of 0.1 to 10. The stretch renders off the command thread, on the engine's
  warp loader (`WarpLoader`, `src/engine/audio/warploader.h`), the way samples load, so a warp setting or a tempo
  change holds up neither the command thread nor a client; the sampler keeps playing the sample before until the
  stretched one is ready, and a voice that sounds keeps its place in the source when the buffer swaps (its position
  scales with the new length). Offline renders wait for the stretch, as they wait for samples to be read. The same
  settings give the same output. A tempo change takes effect at the next graph rebuild, which reads the tempo at the
  transport's position, so playback doesn't follow a tempo ramp until then.
  The Warp mode (p. 718, #1122) picks the stretcher's algorithm (`dsp::StretchPreset`): Music the mix preset of the
  faster engine, for drum loops and mixed material, and Solo, Spectral, Spectral HD and Spectral Vocal the finer
  engine, which is the one that shifts formants: Solo with its single short window, for a fraction of the CPU, the
  three spectral modes with its full multi-resolution analysis. Rubber Band has no separate resolution or vocal setting,
  so those three sound alike; and its ratio stays within 0.1 to 10, not down to 0% as the reference's Spectral modes
  reach. Formant (p. 719) shifts the sample's spectral envelope by that many semitones, without the pitch, in every mode
  but Music; the stretcher is asked for it even at a speed of 100%. Key F, which makes the formants follow the pitch
  of each key, is not there: it needs a stretch per key.
- Slice mode (p. 720) cuts the range between Start and End into slices mapped to the keys from the root key up, each
  at the sample's pitch without loops (p. 735). The Slice mode says how they are cut: Equal divides the range into
  Slices equal parts, Grid puts a boundary every Grid note value at the Sample tempo from Start, and Manual, Transient
  and Transient + Grid put them where the slice markers are, sorted shares of the sample, leaving out markers outside
  Start and End; the positions between the markers make the slices, up to 128. The transient modes find their markers
  with `sampler.slices` (#1122), on the command thread through `analysis::OnsetDetector`, the detection behind hitpoints
  ([hitpoints.md](hitpoints.md)): the transients of the trimmed sample between Start and End whose peak reaches the
  Slice threshold (-60 to 0 dBFS), at least Slice min length (20 to 2000 ms) after the marker before and before End and,
  in Transient + Grid, within Slice grid catch (0 to 100% of the Grid note value at the Sample tempo) of a line of the
  grid that starts at Start. The markers are found when the mode or one of these settings is given to the command, and
  when `sampler.load` with `keepSettings` keeps a transient mode (in A and in B), so that the new sample is sliced at
  once (p. 720). Setting a parameter with `parameter.set` doesn't look again, nor does a new Start, End, Reverse or
  trim, which `detect` asks for. Slice fade in and Slice fade out (p. 720, #1122) fade every slice in
  from its start and out to its end over that many ms; the sample's Fade in and Fade out don't fade slices.
- Up to 128 voices; a new note beyond that takes the oldest. Monophonic plays one note: a note stolen while still held
  plays again when the newer one ends, and with Legato a new note only changes the pitch while the envelope runs on
  (p. 715). The note taken over fades out in 5 ms instead of stopping with a click, and notes still held from before
  Monophonic came on (automation can switch it) end with their note-offs; a legato note fades them out like any other
  monophonic note and takes over only the latest.
- Each voice has its own filter, whose cutoff rises with the key by the key follow share (100 %: exactly with the
  pitch), after Drive's tanh saturation; Drive belongs to the filter section (p. 722) and is off with the filter.
- The pitch, filter and amp envelopes (pp. 722-727) are multi-node: each has up to 512 nodes, a time in seconds from the
  note's start and a level from 0 to 1, and a sustain node, and each voice plays its own run through them in one of the
  modes of p. 724: Sustain holds at the sustain node while the key is held and continues after it on release; Loop
  repeats from the sustain node to the last node while held; One shot plays to the last node whatever the key does;
  Shaper repeats the whole envelope, and the pitch and filter envelopes keep looping after the key goes up while the amp
  envelope stops playing at once. A key released before the sustain node continues with the stages after it, from the
  level it has then. The pitch envelope adds its amount in semitones to the pitch, the filter envelope moves the cutoff
  by its amount in semitones, and the amp envelope is the voice's level; each is scaled by its velocity parameter and
  the key's velocity. The amp envelope's first four nodes are its attack, sustain and release nodes, which the Attack,
  Decay, Sustain and Release parameters set (p. 726), so automating those works. While a pitch or cutoff modulation is
  active, the pitch and the cutoff update every 32 frames, counted per voice, so any block size updates on the same
  frames; with no modulation they are calculated once per block, as before the envelopes and LFOs.

  The nodes are parameters like the others, with ids from 1024 on in strides of one per envelope (node count, sustain
  node, then each node's time and level), so they save with the channel and take part in the A/B settings and track
  presets. Like the drum machine's pads, with more of them than a block's events can hold, they reach the sampler
  with the channel's values (Sampler::setModulationValues at the graph's rebuild), not with per-block parameter
  events, and aren't automatable.
- The two LFOs (p. 728) are monophonic: each is calculated once per frame and feeds all voices. Each has a waveform
  (sine, triangle, saw, pulse, ramp, log, S&H 1, S&H 2) with a Shape, a frequency in Hz or, with Sync, a note value at
  the project's tempo, a start Phase (random with RND, from a fixed hash, so rendering stays deterministic), a
  Retrigger (off, first note, each note) and a Modulation wheel share that scales its output. The pitch, filter,
  volume and pan LFO parameters choose the LFO (none, 1 or 2) and its depth: the pitch and cutoff in semitones, the
  volume in dB and the pan from -1 to 1.
- All Sound Off (controller 120) silences the voices of its MIDI channel at once, One shot ones too, and forgets the
  held keys, so monophonic mode doesn't play a stuck key again when another one ends; Reset All Controllers (121)
  takes the pitch bend back to none. The panel's MIDI Reset sends both (p. 716).
- Loading (#1122): when a channel's sample changes, and for every sampler when a project loads, the audio engine's
  sample loader (`SampleLoader`, `src/engine/audio/sampleloader.h`) reads the file on a thread of its own, so a long
  sample holds up no command. Once it is read the engine runs `audio.updateSamples` on its own, which hands it to the
  samplers that wait for it. Until then a sampler plays the sample before, or nothing if it had none or if it belongs
  to a project that replaced another (`project.load`, `project.new`): the render snapshot's `opened` tells the audio
  engine so, since a channel of the same id keeps its instrument and the sample before is the other project's.
  Starting playback, with `transport.play` or with `transport.record` from stop without a count-in, waits for the
  samples as for the audio tracks' streams (up to 2 seconds); locating and a count-in don't. Offline renders
  (`audio.render`, `mixdown.export`, render in place) wait until every sample is there, so they come out the same every
  time: they log a warning every 30 seconds and fail with an error after 10 minutes (#1343), so a file whose read never
  ends, e.g. on a network drive that stalls, doesn't hold them for good; none of them can be cancelled while it waits.
  The warning and the error name the files still waited for (#1414). An export that fails there puts the transport, its
  settings and the device back and leaves no files, as any export that fails while it renders. Starting playback and the
  offline renders wait only for the files that samplers wait for, not for one being read that none wants any more.
  Files that no sampler waits for any more, after an undo or another project, are dropped from the loader's queue
  unread; the one being read can't be stopped, and the engine's end waits for it. A read that fails plays nothing, as
  a missing file does.
- Trim Sample (p. 715): the sampler plays the part of the file between Trim start and Trim end
  (`processors::trimmedFrames`), parameters after the envelopes' nodes that reach it with them (`setModulationValues`)
  and aren't automatable. Start, End, the loop and the fades are shares of that part, and so are the positions of
  `sampler.normalize` and `sampler.zeroCrossings`.
- Hot swap: the sampler takes the new sample without a lock (`rt::SnapshotPublisher`); voices keep playing on the new
  one. It lets go of the sample before by the next update, once the audio thread has moved on.
- Samples are read through `processors::sharedSample`, which reads a file once while something holds its sample:
  samplers that play the same clip and `sampler.normalize` share it. Who asks for a file while it is read waits for
  that read rather than reading it again. A file that changed (its time or size) is read again, and is read without
  holding up those who ask for other files. `sampler.normalize` still reads a file that no sampler holds on the
  command thread, or waits there for the loader's read of it.

Not yet: Key F (p. 719), the envelope editors' tools, shapes and curves between nodes (pp. 723, 727), Hot Swap Preview
Sample that restores the sample before (it loads the file selected in the [media rack](media-rack.md)), loading
a MIDI part dragged onto the panel (rendered through its instrument, p. 711), and transferring the sample to another
instrument, which needs a plugin wrapper extension for samples. The toolbar's Write Automation (with the write modes,
#122) and preset section are open too (#1122), and so are the warp modes' remaining differences (p. 718): the Spectral
modes stretch down to 0% (Speed stops at 12.5% in every mode), and Spectral HD and Spectral Vocal have no algorithms of
their own (both use the Spectral preset now).

## In the UI

Create Sampler Track is in the Audio menu (`audio.createSamplerTrack`), for the first selected audio event, and in the
sample editor's Range section (`#se-create-sampler`), for the selection range or else the whole event (p. 711). Add
Sampler Track in the Project menu and the track list's context menu (`project.addSamplerTrack`, pp. 143-144, 711)
opens the Add Track dialog on its Sampler page, with Input Routing (All MIDI Inputs, Chord Pads, Not Connected or one
of the visible MIDI input ports, by the names they show as), Output Routing, Event Type (MIDI Part or Pattern Event,
`sampler.create`'s `eventType`, [pattern-editor.md](pattern-editor.md)), Name and Count, which adds empty sampler
tracks with `sampler.create` ([add-track.md](add-track.md)).
The Instrument page offers the Sampler among the instruments too.

**The sampler panel** (`ui::SamplerPanel`, `src/ui/samplerpanel.h`, pp. 712-717, 730) is a panel of the lower zone,
Sampler, that Project > Show Sampler (`window.sampler`) shows; like every panel it can open in a window of its own
([docking.md](docking.md)). It shows the first selected track while that is a sampler track, else only a hint (the
root `.sampler-panel` has the class `.empty`):

- **Toolbar** (pp. 712-716): Undo and Redo (`#sampler-undo`, `#sampler-redo`, p. 712) for the panel's own history
  (p. 730), which run `sampler.undo` and `sampler.redo` and are enabled while the step next to the history's position
  is one of the sampler's among the last 20 (the edit history panel lists them all, [edit-history.md](edit-history.md)),
  Read Automation (`#sampler-read`, p. 712), on while every automation lane of the track
  reads and disabled without lanes, which turns them all on or off in one undo step as the track list's button does
  ([track-list.md](track-list.md)), Switch between A/B Settings (`#sampler-ab`, p. 713), checked and labeled B while the
  B settings play, which runs `sampler.switchSettings`, the event received indicator (`#sampler-received`), Snap to Zero
  Crossing (`#sampler-zero`), Import Audio File (`#sampler-import`, a file dialog, then `sampler.load` with `path`), the
  clip's name (`#sampler-file`), the Normalization Level (`#sampler-level`, -96 to 0 dBFS, p. 735), Normalize Sample
  (`#sampler-normalize`, `sampler.normalize` with that `level`), Trim Sample (`#sampler-trim`, to the range selected in the
  display, else to Start and End) and Revert to Full Sample (`#sampler-full`, also disabled while the sample is whole), which run `sampler.trim` and
  are both disabled in Slice playback mode, where it refuses them (p. 715), Drag MIDI Phrase to Project
  (`#sampler-phrase`, p. 720), only enabled in Slice playback mode, Lock Parameter Settings (`#sampler-lock`), which loads
  keep the settings with (`keepSettings`), and MIDI Reset (`#sampler-midi-reset`). The lock, the level, Snap
  to Zero Crossing and the ruler's format are the user setting `ui.samplerPanel` (`lockParameters`, `normalizeLevel`,
  `snapToZero`, `rulerFormat`; what later versions add to it is kept), so they stay as they were when the panel is made anew, e.g. in a window of its
  own. While the panel's own changes of it are on their way, e.g. during a drag of
  the level, the older ones that `settings.changed` brings back don't set the field back. A change from elsewhere still
  shows: results and events reach the panel in the engine's order, so one made after the panel's last `settings.set`
  comes after that save's answer, when none of the panel's own is on its way. Why a load (a file that isn't audio) or
  Normalize Sample (a silent or missing sample) failed shows in the toolbar's message (`#sampler-message`, `.error`)
  until the next one succeeds or another track is shown; so does MIDI Reset's (no audio device).
  - The event received indicator gets `.lit` for a quarter of a second after a note-on or a controller that the track's
    MIDI input receives: with `midiInput` all, from an input that is among all MIDI inputs (`midi.ports`
    `inAllInputs`); with chordPads or none it stays out. While the panel shows a sampler track it turns
    `midi.activityListen` on for itself and reads the `midi.activity` events.
  - With Snap to Zero Crossing on, a drag of the marker of Start, End or the loop's start or end ends where the sample
    crosses zero nearest to where it was let go (`sampler.zeroCrossings`), still in order and in the drag's undo step;
    so does a drag of a bar, with both its markers in one query. Key commands, such as an undo right after the drag,
    wait for it (`EngineBinding::sendAwaited`); the panel's own mouse input doesn't. The fades' markers and the value
    fields set what they are given.
  - MIDI Reset (p. 716) sends All Sound Off and Reset All Controllers on all 16 MIDI channels straight to the sampler
    (`midi.inject` with `direct`), which stops what it plays, a long One shot sample too, and resets the pitch bend.
- **Waveform display** (`#sampler-display`): the sample's waveform (the part Trim Sample leaves) from `media.peaks`, its
  parts before Start and after End shaded (`.sampler-outside`), the loop (`.sampler-loop`) and the markers
  (`.sampler-marker`, attribute `marker`: Start, End, Loop start, Loop end, Fade in, Fade out, Loop crossfade), placed
  in percent of the sample and mirrored
  when Reverse is on. Without a loop mode the loop and its markers have `.off`. Dragging a marker sets its parameter,
  one undo step per drag; Start stays before End and the loop's start before its end. The fades' and the loop
  crossfade's markers (`.length`, p. 717) mark the end of their lengths: Fade in's lies that far after Start, Fade out's
  before End, Loop crossfade's before the loop's end; dragging one sets the length, no longer than the range from Start
  to End, or for the crossfade than the loop and than what lies between Start and the loop's start, the loop within
  Start and End, as the sampler plays it. They lie below the flags of Start and End and above the loop's, so that those
  can still be dragged where a length of 0 puts a marker on them. Between Start and End at the flags' height, and
  between the loop's markers at the bottom, lies a bar (`.sampler-bar`, attribute `bar`: range, loop; the loop's has
  `.off` with the loop) that the themes show on hover: dragging it moves both markers by as far as the mouse went,
  keeping their distance, and stops at the sample's ends, both parameters in one step and one undo step
  per drag (p. 717).
- **Selection range** (p. 715, #1122): a drag elsewhere in the display (the display is a drag element) selects a
  range of the sample (`.sampler-selection`, `.off` without one), shares of it from its start whether Reverse is on or
  not, so it stays on the waveform it covers. Trim Sample trims to it, sending `sampler.trim` its ends counted from
  the sample's end while Reverse is on, as Start and End are, and with Snap to Zero Crossing first moved where the
  sample crosses zero (`sampler.zeroCrossings`); without one, to Start and End. A click in the display, another
  track, another sample or another trim takes the range away. It is the panel's own and no undo step.
- **Slices** (pp. 714, 720, #1122): the Playback section's Slice mode, Slices, Sample tempo and Grid controls set the
  sampler's slicing. In Manual mode the display shows its slice markers (`.sampler-slice`, attribute `slice`):
  Alt-clicking adds one where it is or takes away the one near it, and dragging one moves it between its neighbours and
  Start and End, one undo step per gesture, through `sampler.slices`; in the Transient and Transient + Grid modes the
  display shows the markers found, which can be moved, added and removed the same way; in the other modes the markers
  are out of sight. Grid mode cuts where the Grid note value at the Sample tempo falls from Start. A change of the
  Slice mode, Sample tempo, Grid, Slice threshold, Slice min length, Slice grid catch, Start, End (the controls, the
  display's markers and the range bar) or Reverse in a transient mode finds the markers again in the same undo step. Warp mode and Formant are in the Playback section next to the warp's other
  controls; Formant is disabled without Warp and in the Music mode (p. 719).
- **Ruler and zoom** (p. 717, #1122): above the display a ruler (`.sampler-ruler`) shows the part of the sample shown,
  from the sample's start and at its own rate, in the format that the arrow button at its right picks
  (`#sampler-ruler-format`: Bars+Beats at the project's tempo and signatures, Seconds, the default, or Samples). Beside
  the display the vertical zoom (`#sampler-vertical-zoom`) raises the waveform up to 64 times; below it the scroll
  slider (`#sampler-scroll`) moves along the sample and the horizontal zoom (`#sampler-horizontal-zoom`) shows from the
  whole sample down to 64 frames around the middle of what it showed, asking `media.peaks` for that part only. Below 256
  frames per pixel the waveform shows sample columns rather than repeated block peaks ([peaks.md](peaks.md)). The
  markers, the bars, the loop and the shades lie in the part shown, markers outside it are hidden (`.out-of-view`), and
  drags count in it. The zoom is the panel's own, the whole sample again with another one.
- **Sections** (`.sampler-section`): Playback, Pitch, Filter, Amp, LFO and Keyboard, a control per parameter of
  `processor.list`'s sampler (`[parameter]`, `#sampler-parameter-<id>`): a toggle for those that are on or off, a
  drop-down list for those with options, a value field for the others, each gesture one undo step (`parameter.set`
  through `EngineBinding::sendStep`). The envelopes' node parameters have no controls of their own: the envelope editors
  below show them.
- **Envelope editors** (`ui::SamplerPanel`, `src/ui/samplerenvelopes.cpp`, pp. 722-727): the Mod toggles in the Pitch,
  Filter and Amp sections' headers (`#sampler-envelope-toggle-pitch`, `-filter`, `-amp`, Show/Hide Pitch, Filter and Amp
  Modulators, p. 722) show the pitch, filter and amp envelope as a graph below the display (`#sampler-envelope-pitch`
  with its plot `#sampler-envelope-plot-pitch`, likewise for the others): a node is a dot on a stem (`.sampler-node`,
  its dot `.sampler-node-dot` with the attributes `node`, `time` in seconds and `level`) at its time, across the
  seconds the graph shows (the last node's time and a quarter more, at least one second, as they were when a drag
  began), and its level, up. A double-click on the curve adds a node there (p. 726) and a double-click on a node takes
  it away (p. 727). A click selects a node (`.selected`; Shift adds one, p. 726), the focused one is `.focused`; a
  drag on the curve draws a rectangle (`.sampler-node-rect`) that selects the nodes in it, Mod+A selects all of them
  and Left and Right step to the previous or next one while the graph has the keyboard focus (`tab-index`, a press in
  it gives it). A drag moves the selected nodes in time, not before the node before them, and in level, and a last
  node never goes past 100 s; with Fixed Mode off (the Fixed toggle above the graph, `#sampler-envelope-fixed-pitch`,
  p. 724) all the nodes after the first selected one move by the same time, with it on only the selected ones. Time
  (seconds from the node before it, as the amp envelope's Attack, Decay and Release read, p. 727) and Level (percent)
  above the graph (`#sampler-envelope-time-pitch`, `-level-`) show the focused node's and set it, the other selected
  nodes moving by the same amount (p. 725). Delete and Backspace take the selected nodes
  away (p. 727); with Fixed Mode off the nodes after them close the gap, with it on they stay where they are, so
  that the Time of the node to the right of the deleted ones grows. The graph's context menu, which a right click
  opens (it selects the node under the mouse unless that is one of several selected), has, as on p. 725, Copy (the
  selected nodes into the panel's clipboard), Paste (at the mouse: the nodes after it move later with Fixed Mode off,
  the nodes it covers go with it on), Replace (the selected nodes by the clipboard's, stretched or compressed to the time from the first selected node
  to the last, p. 727), Duplicate (right after the
  selection), Invert Levels and Reverse Times (around the middle of the selected nodes; Reverse Times refuses a
  selection with unselected nodes between whose times it would pass) and Set Sustain Node, which makes the node
  under the mouse, else the nearest in time, the sustain node (`.sustain`). The first node, the sustain node and the
  amp envelope's first four, its attack, sustain and release nodes, can't be removed, replaced or have their times
  reversed, and those four move only as far as Attack, Decay, Sustain and Release go: the first stays, the second and
  the fourth keep their levels and a stage lasts at most 10 s. Each gesture is one undo step and one
  `sampler.envelope` (`EngineBinding::sendStep`). What it leaves out, as the manual has them: the Edit tool's selection rectangle with its
  six handles, the drag modifiers (Shift for finer steps, Ctrl/Cmd for time only, Alt/Opt for level only) and the
  Ctrl/Cmd insert line (p. 727), the Erase, Draw and Paint tools and the shapes (Select Shape, Save Shape), the Curve between two nodes (the engine's envelopes are straight
  lines), lines between the nodes, Sync Envelope and the Shaper modes' tempo options, and the Env Attack, Decay,
  Sustain and Release quick controls.
- **Keyboard** (`.sampler-key`, attribute `key`): the root key `.root`, keys outside the key range `.outside`; a click
  sets the root key. Above it the root key handle and the key range's handles (`.sampler-handle`, attribute `handle`:
  root, low, high; p. 730) sit on their keys, in a row each, so that none lies over another however narrow the keys
  are (the low one on top, the high one in the middle, the root key's at the bottom, each a key wide); dragging one
  sets its key, one undo step per drag, and the range's low key stays at or below its high one.
- The markers and the handles are RmlUi drag elements (`drag: drag`): a drag ends at its `dragend`, wherever the button
  goes up, outside the window too. Like every drag of the app it also ends when its window loses the focus with the
  button held, e.g. to Alt+Tab, since the button may then go up over another application, where the window doesn't
  hear it (`SdlWindowSystem`, #1191).
- A file dropped on the panel loads into the sampler (`sampler.load` with `path`, p. 710), and so does an audio event
  dragged onto it from the event display (`sampler.load` with `event`, its section as Start and End; #1122): the event
  display hands a drag of events that ends outside it to `EventDisplay::onDropEvent` while the panel is in the project
  window's lower zone, and to `EventDisplay::onDropEventElsewhere` from its RmlUi drag's `dragend` when the panel is
  in a window of its own; the events move only when nothing takes them. Both keep the settings with Lock Parameter
  Settings.
- **Drag MIDI Phrase to Project** (pp. 720, 735-736, #1122): the button is a drag element (`drag: drag-drop`) whose
  attribute `phrase` names the sampler track while it is enabled. Dropped on a track's lane in the event display, which
  hears the drop (`dragdrop`), it runs `sampler.slicePhrase` with that track and the time there, so the part plays the
  slices in their order and its notes can be moved to play them in another. In a window of its own the drop ends
  outside the panel window: its `dragend` (`SamplerPanel::onPhraseDrop`) reaches the event display through the app, at
  the same point of the project window. Both drags work between windows on native Wayland too
  ([cross-window-drags.md](cross-window-drags.md)).
- **Key commands** (p. 717, #1122): a press in the display gives the panel the keyboard focus. The panel is the focus
  zone `sampler`, where the project window's zoom keys zoom the display instead ([key-commands.md](key-commands.md)):
  H and G (`samplerPanel.zoomIn`, `samplerPanel.zoomOut`) halve and double the part shown around its middle, as far
  as the horizontal zoom goes, Shift+H and Shift+G (`samplerPanel.zoomInVertically`, `samplerPanel.zoomOutVertically`)
  double and halve the waveform's gain from 1 to 64 times, and Shift+F (`samplerPanel.zoomFull`) shows the whole
  sample.

## Tests

`tests/sampler_tests.cpp`: the sampler on its own (pitch, tuning, key range, start and end, reverse, every loop mode and
loops shorter than a step, one shot, slices, monophonic and legato with the fade of the note taken over and notes held
from before, the amp section and envelope, the filter types, key follow and drive, letting go of a swapped sample),
`sharedSample`, the commands and their names, the pool, track presets, removing clips, importing and saving, and offline
renders of a sampler track against the sample itself and the golden file `sampler-track-phrase`, then a hot swap and its
undo; `tests/rtcheck_tests.cpp` plays it with every loop mode, slices and the filter without allocating;
`tests/sampleeditor_ui_tests.cpp` and `tests/audiofunctions_ui_tests.cpp` create sampler tracks from the UI;
`tests/sampler_ui_tests.cpp` drives the sampler panel (following the selection, toggles, value fields, markers, the
keyboard, dropped files, Normalize Sample) and the Add Track dialog's Sampler page; `tests/backup_tests.cpp` backs one
up with `removeUnused` and `minimize`. #1122 added the sample loader's own tests and a legato note after Monophonic came
on to `tests/sampler_tests.cpp`, with the engine's side of a load while the dummy device plays in real time: a read held
back (`Engine::setSampleReader`) leaves `sampler.load` and later commands running and the sampler silent, the posted
`audio.updateSamples` alone hands the sample over, and a project loaded over another doesn't play the other's sample
meanwhile. It added the load and Normalize Sample messages for dropped and imported files, the lock and level as a user
setting, the keyboard's handles, and drags released outside the window to `tests/sampler_ui_tests.cpp`. #1180 and It
also audits the panel, its empty state, an open envelope and the envelope context menu in pseudo mode.
#1191 added a key held from polyphonic mode that a monophonic note goes back to, the loader waiting only for the files
asked for and its end, `sharedSample` reading a file asked for while it is read once, and, with the read held back, a
hot swap that plays the sample before on, a project loaded while the one before reads, playback waiting for the
samples while locating doesn't, an undo dropping a file waiting, and an offline render that waits however long a read
takes, with `audio.updateSamples` out of `engine.commandLog`; the real-time tests are tagged `[realtime]`. The UI tests
got the level's quick changes, the handles side by side and the low one stopping at the high key, a drag that ends
when the window loses the focus, the message going with another track and its tooltip, and Import Audio File when the
panel closed while the dialog was open.
#1200 added recording from stop that waits for the samples unless a count-in plays, the handles apart on a narrow
keyboard, and a change of the panel's setting from elsewhere right after the panel's own quick ones.
#1122 also added the bars that move Start and End or the loop together to `tests/sampler_ui_tests.cpp`, and glide with
and without Fingered, the fades from the sample's start and from Start, and the loop crossfade and its limit to
`tests/sampler_tests.cpp`, the new parameters to the real-time test and the fades to the settings that `keepSettings`
doesn't keep.
#1122 added the markers of the fades and the loop crossfade to `tests/sampler_ui_tests.cpp`, then MIDI Reset's
messages, Snap to Zero Crossing at the end of a marker's and a bar's drag and the event received indicator, which a
note-off and an input outside all MIDI inputs don't light; `tests/sampler_tests.cpp` got All Sound Off and Reset All
Controllers, which also forgets the held keys, and `sampler.zeroCrossings`, reversed too.
#1343 added the warnings at every round of an offline render's wait for a sample and the error after the last of its
20 rounds, tested with rounds of 20 ms instead of 30 s (`Engine::setOfflineSampleWait`), and checks that starting
playback and recording from stop answer only after the held read is released. #3222 added the loader's states for
missing and unreadable samples to `tests/sampler_tests.cpp`.
#1122 then added to `tests/sampler_tests.cpp` the pool folder Sampler Tracks that files loaded into samplers, and
imported samplers' samples, go into, and to `tests/sampler_ui_tests.cpp` the ruler with its format and the zoom
sliders, with a marker's drag while zoomed in. Then `sampler.create`'s `midiInput` went into `tests/sampler_tests.cpp`,
and the Add Track dialog's Input Routing and the toolbar's Read Automation into `tests/sampler_ui_tests.cpp`.
#1122 then added the zoom's key commands and an audio event dragged from the event display onto the panel to
`tests/sampler_ui_tests.cpp`.

#1122 added the pitch, filter and amp envelopes and the two LFOs (reference manual pp. 722-729): to
`tests/sampler_tests.cpp` the pitch envelope's amount, ramp over time and velocity scaling, the filter envelope moving
the cutoff, the amp envelope's modes and nodes beyond its attack, sustain and release nodes, the LFOs' volume, pitch,
retrigger, modulation wheel and tempo sync, and their determinism with the random waveforms, plus the nodes and LFO
settings as parameters that the A/B settings and the project keep and that reach the instrument in a render;
`tests/rtcheck_tests.cpp` got the envelopes and LFOs at their extremes without allocating; `tests/sampler_ui_tests.cpp`
got the new sections' controls. The review of #2257 added a key released during the attack, which then fades from its
level over the release time, the Shaper envelopes after the release (the pitch and filter ones looping on, the amp one
stopping at once) and the modulation's update frames not depending on the block size, to `tests/sampler_tests.cpp`.
#1122 then added the quality modes, Turntable and the slices' fades (reference manual pp. 718, 720): to
`tests/sampler_tests.cpp` High, Best and Extreme keeping the sample at the root key and filtering what an octave up
would alias while passing 1 kHz, Vintage's 12 bits and lower rate at each turntable speed, and the slices' fades;
`tests/rtcheck_tests.cpp` plays every quality and speed with the slices' fades without allocating, and
`tests/sampler_ui_tests.cpp` checks their controls.
#1122 then added Trim Sample: to `tests/sampler_tests.cpp` a trimmed sampler playing its part forwards and reversed,
and `sampler.trim` to Start and End, to a range and back to the full sample, reversed, in A and B, with Normalize
Sample and Snap to Zero Crossing on the trimmed sample and undo; `tests/sampler_ui_tests.cpp` trims and reverts from
the toolbar, the display showing the part played. Then `tests/sampler_ui_tests.cpp` got the display's selection
range, which a click takes away and Trim Sample trims to, reversed and with Snap to Zero Crossing too.
#1122 then added `sampler.slicePhrase` to `tests/sampler_tests.cpp`: the slices' notes from Start to End at 120 BPM,
one undo step, at the cursor onto a MIDI track at another tempo with a trimmed sample, no notes above key 127, and
what it refuses; `tests/sampler_ui_tests.cpp` drags Drag MIDI Phrase to Project onto the sampler track's lane.
#1122 then added the slicing modes (reference manual pp. 714, 720): to `tests/sampler_tests.cpp` grid slicing at the
sample's tempo and manual markers, sorted and within Start and End, and `sampler.slices` with its settings, trim, load
and undo and what it refuses, the phrase's notes following grid and manual slices; `tests/sampler_ui_tests.cpp` the
Slice mode, Sample tempo and Grid controls and adding, dragging and removing a slice marker with Alt-click.
#1122 then added warped playback (reference manual p. 718): to `tests/sampler_tests.cpp` the unit cases that Sync
stretches a sample to twice its length at half the project tempo at the same pitch, Speed the same without sync, and
100% as it is, and `sampler.warp`'s settings, one undo step, saving and loading and what it refuses, and an offline
render in which a 1 s sample that is 2 beats at 120 BPM fills 2 beats at 60 BPM, and the phrase at that tempo
following the stretched slices; `tests/sampler_ui_tests.cpp` checks the Warp, Sync, Original tempo and Speed
controls.
The review of #2530 then moved the stretch off the command thread: `tests/sampler_tests.cpp` checks that a warp command
returns while the stretch is held back and that an offline render waits for it, that the sampler plays the sample
before until the stretch is ready and a sounding voice keeps its place in the longer buffer, and that Quality and
Turntable don't apply while Warp is on; `tests/sampler_ui_tests.cpp` checks that the panel disables them while Warp is
on.
#1122 then let an audio event and Drag MIDI Phrase to Project cross windows: `tests/sampler_ui_tests.cpp` drags an
audio event from the event display onto the panel in a window of its own, keeping the lock's settings, and drags Drag
MIDI Phrase to Project from the panel in a window of its own onto the sampler track's lane.
#1122 then added the warp modes, Formant and transient slicing (reference manual pp. 718-720): to
`tests/sampler_tests.cpp` every warp mode stretching at the sample's pitch, formants shifting in every mode but Music,
the warp loader stretching once per mode and formant, the transient slice modes playing their markers, and
`sampler.slices` finding the markers of a clip of bursts with the Threshold, Min length, Grid catch, Start, End and
Reverse, the phrase following them, the user's own markers replacing them, its checks, and `sampler.warp`'s mode and
formant, saved and refused; `tests/sampler_ui_tests.cpp` checks that Formant is disabled without Warp and in Music, and
that a change of a setting in a transient mode finds the markers again in one undo step.

The panel's own undo history (#1122, pp. 712, 730): `tests/sampler_tests.cpp` marks the steps of a sampler's settings,
its A/B switch and the first sample's pool folder, and refuses the mixer's, the name's, another sampler track's and the
20-step limit; `tests/sampler_ui_tests.cpp` has Undo and Redo enabled and disabled as the history says and moving a
setting back and forth.

The envelope editors (#1122): `tests/sampler_tests.cpp` has `sampler.envelope` set, shrink and undo an envelope's nodes,
set the amp envelope's Attack, Decay, Sustain and Release and what it refuses; `tests/sampler_ui_tests.cpp` has a case
that adds (double-click) and moves (the later nodes following) nodes, one that sets the sustain node (context menu),
removes nodes with the mouse (the sustain node refused) and drags the amp envelope's sustain node, one that selects
nodes (click, Shift, rectangle), moves them together with Fixed Mode off and on, and sets the focused node's Time (from
the node before it) and Level, and one that selects with Mod+A and the arrow keys, deletes the selected nodes with
Fixed Mode off and copies, pastes and inverts them from the context menu; another case keeps a group selected after a
real drag (the Click that ends it is ignored), one replaces nodes with a clipboard longer and shorter than the
selection, one reverses times (and refuses when unselected nodes would change places), and one pastes before the
sustain node (which stays on its node), duplicates and deletes with Fixed Mode on.
