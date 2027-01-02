# Built-in processors and plugins

GNUbase's own processors, which run inside the engine (#114).

- GNUbase's built-in processors (`src/engine/processors`) are `graph::Processor`s that run in the engine: the mixing effects (#114), and test processors: signal generators (sine, noise, impulse), a position probe for transport tests, a note probe that outputs how many notes sound and the sum of their pitches, gain and pan, and a polyphonic test synth, so MIDI-to-audio paths are tested before plugin hosting. Each one handles parameter changes and notes at their sample offset, reports its latency and tail, and forgets its past on `reset`. `processor.list` returns them with their parameters' ids, ranges, defaults, units and, for stepped parameters, the names of their values; `processors::createBuiltin` creates one by id.
- The **mixing effects** are a parametric EQ (six bands, each a cookbook bell or shelf or a Butterworth low or high cut
  of 6 to 48 dB/oct), a gate, a compressor (soft knee, peak or RMS detection), a look-ahead limiter (1 ms of latency, no
  sample above its ceiling; sample peaks, not true peaks), a delay (time in ms or a note value at the tempo, feedback,
  ping-pong, a loop that saturates softly above 0 dB, and a side-chain input that ducks the echoes while a signal
  arrives on it, reference manual pp. 558-559), an algorithmic reverb (Schroeder/Freeverb combs and allpasses with the
  decay as an RT60 time) and dither (TPDF to 8 to 24 bits, optional noise shaping). Their DSP lives in cores in
  `src/engine/dsp` that know nothing of graphs or plugins: prepared off the audio thread, then processing in place
  without allocating or locking, flushing tiny values in their feedback paths so nothing decays through subnormal
  numbers, and seeding their randomness, so they process the same way on every run (rule 6). They work sample by sample
  and take parameter changes at their frame, so the block size doesn't change their output either. Parameter changes
  glide instead of jumping, so automation doesn't click, unless a host sets the equalizer's quick transition and it
  takes them at once: gains and mixes with a one-pole, EQ frequency, gain and Q by designing the filters anew along the
  way (a band that is off and has no filter sections left takes them at once, so that it comes in at them), delay and
  reverb lines by changing their length smoothly and reading between samples. Values set before the first block after a
  reset apply at once. `processors::Effect<Core>` runs a core as a processor, and the channel strip will use the cores
  directly.
- The **modulation effects** (#3361, `src/engine/processors/modulation.h`): a chorus and a two-stage chorus, a flanger,
  a phaser, a tremolo, a chopper, a vibrato and an auto pan. Chorus and two-stage chorus double the signal with detuned,
  swept delays, with a sine or triangle waveform, stereo spread and Lo/Hi filters; in the two-stage chorus the last
  stage outputs only its delayed signal. The flanger sweeps a comb and the phaser four all-pass stages, both with
  feedback, an LFO or Manual sweep, Lo/Hi ranges (the flanger) and Lo/Hi filters; their effect signal is scaled by
  sqrt(1 - feedback²), and their tails follow the feedback and the longest delay. Tremolo and chopper modulate the
  level, the chopper alternating between the channels unless Mono is on; vibrato modulates pitch with a swept delay and
  reports its base delay as latency, delaying the channels after the second by it too; auto pan moves the stereo
  position with sine, triangle, square or random curves, Link making it a volume chop, with Phase, Factor, Smooth and no
  panning on mono channels; the square wave's edges take 2 ms, and random one shot returns to its first value at each
  period's end. The rate is free in Hz or synced to the tempo with straight, dotted and triplet note values. Synced and
  playing, the phase comes from the project position through the transport's segments and tempo map, so a render is the
  same wherever it starts and follows tempo changes and ramps; free while playing it starts from the project position
  and counts on, so a changed rate doesn't jump. Modulation jumps smooth out over g_smoothingSeconds, and the delay
  lines read with cubic interpolation. The Lo/Hi filters glide in octaves as the equalizer's do. All except the chopper
  and the five further modulation effects below have a side-chain input, whose twice-smoothed envelope above the
  Threshold replaces the LFO, and for auto pan moves the Width; without a side-chain it follows silence, letting its
  effect run out. Each has factory presets (`builtinPrograms`). `tests/modulationeffects_tests.cpp` checks each effect's
  behavior, the tempo sync through tempo changes, ramps and cycle jumps, the free rate at a project position, the
  side-chain envelope, threshold and removal, the tails, presets, golden files of every effect plain, tempo-synced while
  playing from a position other than 0 where they support it, and with a side-chain signal where they have one, the
  switches and cycle jumps without clicks, the square edges, the gliding filters, feedback level, no dry signal in the
  two-stage chorus, insertion, automation, saving with the project and loading a preset through the engine, and the same
  render with one and four processing threads; `tests/effects_tests.cpp` runs them in its reset, determinism and
  block-size checks, and `tests/rtcheck_tests.cpp` checks their real-time behavior.
- The **filter effects** (#3361, `src/engine/processors/filters.h`, plug-in reference pp. 129-136): an auto filter, a
  dual filter, a morph filter, a wah and a step filter. The auto filter is a low-pass, band-pass or high-pass biquad
  with Resonance and Mix; in Auto mode its cutoff follows the peak envelope of its input or its side-chain signal mapped
  in decibels, from -48 dB to 0 dB across Range octaves starting at 100 Hz, with Attack and Release, while Manual mode
  uses Frequency; its Gate mutes the output below -50 dB and keeps tracking while it is off. The dual filter is a low
  pass below Position zero and a high pass above it, the cutoff rising towards 20 kHz as Position nears zero, with
  Resonance for ringing; at zero it passes the signal dry and blends to the filter over the first five units either
  side. The morph filter mixes Filter A (low pass of 6, 12, 18 or 24 dB/oct, or band pass of 6 or 12) and Filter B (high
  pass of 6, 12, 18 or 24, or band reject of 6 or 12) at one Frequency and Resonance factor, with Morph factor between
  them; band slopes count the dB per octave on each side of the band, so a one-biquad band pass or band reject is 6
  dB/oct. The wah interpolates the low and high pedal positions' frequency, width (resonance, Q from 0.5 to 8) and gain
  across Pedal, as one band pass for 6 dB/oct and two in series for 12 dB/oct, both at 0 dB at the peak; its side-chain
  input's envelope, mapped in decibels like the auto filter's, moves its pedal. The step filter multiplies the base
  cutoff in ±3 octaves and offsets the base resonance by ±50% from 16-step cutoff and resonance patterns in eight
  pattern slots (their 256 step parameters have ids 16 and up), with random deviation each pattern cycle, a rate as a
  straight, dotted or triplet note value synced to the project position through the tempo map or a free rate in Hz when
  Sync is off, glide between steps, Hard clip in Modern mode, Mix and Output. The auto filter's and the wah's channels
  are linked, one detector following the loudest channel, so every channel gets the same cutoff. Their filters are
  designed only while the smoothed values move, every 16 frames counted from the last reset, and slide from one design
  to the next with `Biquad::between`; discrete switches (filter types, Filter A and B, Slope, Modulation Auto and
  Manual, the step filter's Filter mode and Hard clip) glide the same way, so the block size changes nothing and nothing
  clicks. Each has factory presets (`builtinPrograms`). MIDI triggering of the step filter's steps with Sync off
  (plug-in reference p. 134) and the wah's MIDI pedal control (p. 136) is in #3427. The step filter's control panel
  edits its 256 steps in a grid of eight patterns by sixteen steps each for cutoff and resonance.
  `tests/filtereffects_tests.cpp` checks each effect's behavior, the dual filter's neutral zero, the wah's slopes and
  peak, the linked channels, the envelope and its decibel mapping, the side-chain, threshold and removal, the step
  timing and pattern slots, the free rate at a project position, random deviation, glide, hard clip, presets, golden
  files of every effect (plain, tempo-synced for the step filter, and side-chained for the auto filter and the wah), the
  changes and switches without clicks, the gate, insertion, automation through a lane on a cutoff, saving with the
  project and loading a preset through the engine, and the same render with one and four processing threads;
  `tests/effects_tests.cpp` runs them in its reset, determinism and block-size checks, `tests/rtcheck_tests.cpp` checks
  their real-time behavior, `tests/plugin_api_tests.cpp` checks the side-chain ports of the auto filter and the wah and
  none on the others, and `tests/plugincommands_tests.cpp` checks their side-chain routings through the engine.
- The **further modulation and filter effects** (#3361): a rotary speaker, a ring modulator, detuned voices, a frequency
  shifter and a metallic comb (`modulation.h`), and a very steep low-pass (`filters.h`). The rotary speaker turns a horn
  and a bass rotor at Stop, Slow or Fast speed with their own slow and fast speeds and acceleration (or a modulated
  speed), a two-pole crossover, overdrive, microphone angle, phase and distance, amplitude and frequency modulation, mix
  and output. The ring modulator multiplies the signal by a square, sine, saw or triangle oscillator whose frequency
  follows Frequency ±2 octaves around the Low, Mid or High range, an envelope follower with Attack, Decay and Lock R>L,
  and an LFO itself modulated by the envelope, with a Roll-off low pass, LFO Invert for the right channel, mix and
  output. Detuned voices add up to four delayed voices, each with a relative detune and delay, across the stereo
  spectrum with Spatial, a Natural (cubic) or linear pitch read, humanize modulation of detune and delay when not
  static, mix and output; the crossfade between the two fading taps and the direct read, and the humanize terms when
  Static detune or Static delay switches, glide with `JumpSmoother`. The frequency shifter shifts every frequency by
  Shift Hz with a windowed 127-tap Hilbert FIR, Feedback and Mix between the delayed dry and shifted signal, and reports
  its 63 frames of latency. The metallic comb feeds a band-passed delayed signal back into a delay tuned by Tone, with
  Sharpness as the band pass's width, Feedback, a sine sweep or a tempo-synced modulation of the tone, Mono and mix; the
  band pass is a 0 dB-peak cookbook biquad whose coefficients glide with `DesignMorph` every 16 frames as the steep
  low-pass's do, so the feedback loop stays stable at every Tone and Sharpness. Output scales the whole signal, dry and
  wet, in all four. The steep low-pass cascades eight Butterworth sections (16 poles, 96 dB/oct) with a gliding cutoff
  and an optional resampling stage that holds the input at twice the cutoff, folding high frequencies into the pass
  band. Each has factory presets (`builtinPrograms`); the metallic comb is the only one of them synced to the tempo.
  `tests/modulationeffects_tests.cpp` and `tests/filtereffects_tests.cpp` check their behavior, switches and automation
  without clicks, the detuned voices' detune glide and humanize switches, the Output scaling, the metallic comb at full
  feedback with full-scale input, the ends of the feedback and filter parameters at 44.1 and 96 kHz, presets, golden
  files, insertion, automation, saving with the project and the same render with one and four processing threads;
  `tests/effects_tests.cpp` runs them in its reset, determinism and block-size checks, and `tests/rtcheck_tests.cpp`
  checks their real-time behavior. MIDI triggering of the effects is in #3427, as audio effects have no MIDI input.
- The **multi-effect** (#3361, `src/engine/processors/multieffect.h`): six modules in a chain, each one of volume,
  pan, filter, chorus, flanger, compressor, reverb or delay (or off), with its own drawn modulation curve of eight
  points, a mix, a target (for the filter, frequency or Q), smoothing and the controls its type has: filter type;
  flanger feedback; compressor threshold, ratio, attack, release and make-up; reverb predelay, decay, size and damping.
  The curve sets the module's target over its range: volume and compressor trigger level in decibels from -60 to 0,
  pan from left to right, filter frequency from 20 Hz to 20 kHz or Q from 0.5 to 8, chorus and flanger rate from 0.05
  to 20 Hz, reverb mix, and delay time from 10 ms to 1 s. Its phase runs at a tempo-synced note value or a free rate,
  or follows the envelope of the main input or a side-chain input, added to the curve (Continuous) or triggering one
  cycle above Threshold with Attack and Release (1 Cycle). Mix and Output scale the whole signal. The filter designs
  its biquad every 16 frames and glides with `DesignMorph`; the delay lines and the reverb run sample by sample. Each
  has factory presets (`builtinPrograms`). `tests/modulationeffects_tests.cpp` checks the modules, the curves, the
  tempo position, the side-chain modes, the trigger without clicks, the ends of the module parameters and its golden
  files (plain, tempo-synced and side-chained); `tests/effects_tests.cpp` runs it in its reset, determinism and
  block-size checks, and `tests/rtcheck_tests.cpp` checks its real-time behavior. Its control panel shows the controls
  of each module's chosen type and eight faders for its curve points; `tests/inserts_ui_tests.cpp` checks the panels
  of all new filter and modulation effects, the step filter's grid, the multi-effect's panel and their texts in
  pseudo mode.
- The **drum chain** and the **voice chain** (#1873, `dsp::DrumChain` and `dsp::VoiceChain` in `src/engine/dsp/chains.h`)
  have the usual processing for drums and for vocals in one effect each, for quick results without an insert chain. The
  drum chain has a transient shaper (attack and sustain, whatever the level), a compressor, saturation, an equalizer
  (low shelf, bell, high shelf) and a second compressor mixed with the signal (parallel compression), and a mix between
  its input and all of that. The voice chain has a low cut, a de-esser (a high shelf that follows a compressor's
  reduction of the high band), a compressor, the same equalizer, saturation, and sends to a short delay and then, with
  its echoes, to a reverb; its tail is theirs. The compressors, equalizers, delay and reverb are the cores above; the
  transient shaper, the saturation (tanh, not oversampled) and the de-esser are the chains' own. Every section has a
  switch that fades it; one that is off costs nothing, a chain with all of them off passes the audio unchanged, and a
  section that comes back starts anew. Neither chain adds latency. Each has four factory presets
  (`processors::builtinPrograms`): Punchy Kit, Tight and Dry, Crushed Room and Warm Vintage for drums, Clear Lead, Warm
  Ballad, Voice-over and Airy Backing for vocals. `plugin.presets` lists them and `plugin.loadPreset` loads them like
  any plugin's, beside the user's own preset files ([plugin-slots.md](plugin-slots.md#presets-72)).
  `tests/effectchains_tests.cpp` checks each section, the switches, the tail, golden files of a drum loop and a vocal
  phrase through three presets each, the same render with one and four processing threads, and presets through the
  engine; `tests/effects_tests.cpp` and `tests/rtcheck_tests.cpp` have both chains in their checks of every effect.
- **Built-in plugins:** `processors::BuiltinFactory` and `BuiltinPlugin` (`builtinplugin.h`) offer every built-in
  processor through the plugin API ([plugin-api.md](../plugin-api.md)), ids `builtin:<processor id>`: ports, parameters
  with sample-accurate changes and value names, state, latency and tail. Plugin slots host them like any other plugin,
  inside the engine. The MIDI effects are `builtin:` plugins too, with a note port in and out instead of audio ports,
  which the MIDI insert and send slots host ([midi-effects.md](midi-effects.md)). Built-in effects with a side-chain
  input (the compressor, the gate and the delay) report it after their main input as an optional port and switch it
  with `AudioPortsActivation` between blocks; while it is on, its signal drives the detector of the compressor and the
  gate, so the main signal gets the gain that gives, and ducks the delay's echoes while it is above the delay's
  Threshold, so that they come back once it drops below it; off, which is the default, the detector of the compressor
  and the gate follows the main input and the delay's echoes play. `processor.list` and `BuiltinInfo` give each
  processor's `sideChainInputs` (#74). `tests/effects_tests.cpp` (`a side-chain input ducks the delay's echoes`) checks
  the ducking, its threshold, its release and a reset; `tests/plugin_api_tests.cpp` that the
  delay's port sits after its main input, and `tests/plugincommands_tests.cpp` (`the delay's echoes are ducked by its
  side-chain signal`) that a source channel keys it through the engine.
- **Drum machine:** the drum track's instrument (`processors::DrumMachine`, `drummachine.h`), 128 pads that play samples or percussion synths, with a global delay and reverb: [drum-track.md](drum-track.md).
- **Sampler:** the sampler track's instrument (`processors::Sampler`, `sampler.h`), which plays a pool clip chromatically or in slices: [sampler-track.md](sampler-track.md).
- **MIDI effects:** an arpeggiator, a chord generator and a transformer-style effect (`processors::MidiEffect`, `midieffects.h`) for the MIDI insert and send slots of MIDI and instrument tracks, listed by `midiEffect.list`: [midi-effects.md](midi-effects.md).
