# Audio functions

Analyzing the audio of events (#147, reference manual pp. 603-609): Detect Silence, the Spectrum Analyzer and
Statistics.

## In the engine

The measurements are in `src/engine/analysis` ([analysis.md](analysis.md)), the commands in
`src/engine/document/audiofunctions.cpp`. The analysis commands return a job immediately (version 2 for the original
four commands, version 1 for `clip.estimatePitch`): the source media and range are copied on the command thread, and the
job reads and measures the file in blocks. `job.progress` reports progress, `job.cancel` cancels between blocks, and
`job.finished` and `job.get` contain the measurements in `job.result`. File errors fail the job. Positions are clip
sample frames; `start` and `end` default to the whole clip. Read-only analysis results describe the captured source even
if the document changes meanwhile.

| Command | What it does | Reference |
|---|---|---|
| `clip.detectSilence` | Analyze: the sections of `clip` from `start` to `end` that aren't silent, by start | pp. 603-606 |
| `event.stripSilence` | A job analyzes audio `events`, then applies Strip Silence, Add as Regions and Apply Fades in one edit | pp. 603-606 |
| `event.applySilenceSections` | Applies measured `sections`, one array per event, only at the given project `revision`; no file I/O | |
| `clip.addSilenceRegions` | A job analyzes whole `clips`, then adds a region of each for every non-silent section in one edit | pp. 603-606 |
| `clip.applySilenceRegions` | Applies measured `sections`, one array per clip, only at the given project `revision`; no file I/O | |
| `clip.spectrum` | The average spectrum from `start` to `end`, per channel | pp. 607-608 |
| `clip.statistics` | The statistics from `start` to `end`, per channel, and its loudness | p. 609 |
| `clip.estimatePitch` | The strongest fundamental in Hz per channel, or null without a clear pitch | p. 609 |

- **Detect Silence** (`analysis::SilenceDetector`). A section opens at the first frame where a sample of any channel
  reaches the open threshold and closes after the last frame that reaches the close threshold (at most the open one),
  once 20 ms have stayed below it, so that a tone's zero crossings don't close it. Once open, a section stays open
  for at least Minimum Time Open, joining what sounds within it; once closed, none opens before Minimum Time Closed
  has passed. Pre-roll and Post-roll widen the sections, which join where they then overlap. Thresholds are dBFS (-120 to 0, defaults -20 and -30), times milliseconds
  (defaults 10, 100, 0 and 0).
- **Process** (`event.stripSilence`, one undo step, "Detect silence"): `regions` adds a region of the clip per section
  ([sample-editor.md](sample-editor.md)), named `regionName` and a number counting from `autoNumberStart` across the
  events; `strip` (the default) splits each event at the sections' edges (`event.split`) and removes the silent parts
  (`event.remove`); `fades` gives each resulting event edge inside the processed range, its boundaries included, a fade
  of that many milliseconds, at most half the event's played length in frames at the clip's sample rate (`fadeRoom`,
  [warp.md](warp.md)), and within the room left by a preserved opposite fade (`audioEvent.setFades`). Edges outside the
  range keep their existing fades. Without a range, all resulting events get both new fades, including at their original
  edges. The job posts `event.applySilenceSections` to the command thread with its measured sections and the project's
  starting revision. That edit runs those commands as part of it (`ProjectModel::runEdit`). An edit, undo, redo or
  project replacement during analysis fails the job rather than applying stale sections. Stripping a silent or locked
  event is an error. `event.stripSilence` cannot be part of a history transaction; the apply command can.
- **Spectrum** (`analysis::PowerSpectrum`, `analysis::spectrumCurve`): Welch's average power spectrum, as
  `audio.analyze` measures it, at points 1/24 octave apart from 20 Hz up to the Nyquist frequency. Each point has the
  level of the strongest bin within 1/48 octave of it, or between the bins next to it where they are farther apart,
  scaled by the window's noise bandwidth so that a sine reads its peak level: a full-scale sine 0 dBFS, up to 0.8 dB
  less between bins.
- **Statistics** (`analysis::StatisticsMeter`): per channel the lowest and highest sample, the peak, the DC offset (the
  mean, also in percent), the bit depth (the fewest bits b for which every sample times 2^(b-1) is whole, 32 for
  floating point beyond 24), the estimated fundamental pitch, the RMS of every sample and the highest RMS of 50 ms
  windows 10 ms apart, both as AES17 has them (a full-scale sine is 0 dB). Loudness and true peak come from the loudness
  meter ([metering.md](metering.md)), which the audio is fed through offline: maximum momentary and short-term loudness,
  integrated loudness, loudness range and the true peak per channel, 4 times oversampled, of up to 16 channels; channels
  beyond have their sample peak as true peak. Loudness uses WAVEFORMATEXTENSIBLE speaker masks from WAV when their set
  bits match the channel count. FLAC reads the case-insensitive Vorbis comment field specified in [RFC
  9639](https://www.rfc-editor.org/rfc/rfc9639.html#section-8.6.2), or its standard layout without a usable tag. FLAC
  masks can leave trailing channels unassigned, including every channel with a zero mask; these have unit weight. Ogg
  Vorbis files of one to eight channels have the speakers of [Vorbis I, section
  4.3.9](https://www.xiph.org/vorbis/doc/Vorbis_I_spec.html), AAC files those that the decoder names. Both are decoded
  into WAVE's order ([file-import.md](file-import.md), #3117), so the statistics list their channels as L R C LFE Ls Rs,
  not in the codec's order; Ogg Vorbis files exported from a layout that Vorbis doesn't have count as files without a
  usable layout. AIFF reads the
  CHAN chunk (Apple's channel layout): its bitmap of the same speaker bits, its channel descriptions' labels, or a
  layout tag of the common layouts from mono to 7.1. A bitmap with fewer bits than channels leaves the trailing channels
  unassigned, with unit weight; a bitmap with more, or descriptions or a tag for another channel count, is ignored.
  Front speakers weigh 1, back and side surrounds 1.41 and LFE 0. LFE still contributes to true peak and its channel
  statistics. Files without a usable layout use the default [channel format](channel-formats.md) for their count, or
  unit weights for the first 16 channels when the count is unknown. Top speakers have unit weight. Of an AIFF file's
  layout only the first eight speakers count; the channels after them have unit weight.
- **Pitch** (`analysis::PitchEstimator`, also used by Statistics): scans each channel in fixed memory, averaging samples
  down to about 12 kHz and keeping the loudest 2048-sample window by its energy without DC. The window's spectrum
  (Hann-windowed, zero-padded to 8192 points) gives every candidate fundamental from 40 to 2000 Hz a harmonic salience:
  the magnitudes of its harmonics, weighted down with their number. The strongest salience is the estimate, except that
  a subharmonic whose series carries nearly as much is the fundamental instead, so that louder overtones don't move a
  note's pitch and polyphonic audio gives its strongest root, a chord's root when it is the loudest. A parabola through
  the salience around the winner refines it between bins. The fundamental's own bin must carry a share of the loudest
  harmonic, so that a tone above 2000 Hz doesn't return as its subharmonic, and the strongest salience must stand clear
  over the average and median one, so that noise, drums and a flat salience give null, as do silence, DC and windows
  shorter than 50 ms. The job reports `clip`, `frames` and `channels`, each with its zero-based `channel` and nullable
  `pitch`; it supports the usual clip range and cancellation.

## In the UI

The Audio menu has Advanced > Detect Silence..., Spectrum Analyzer and Statistics, the UI commands
`audio.detectSilence`, `audio.spectrumAnalyzer` and `audio.statistics` of the event display. They open separate,
nonmodal windows for the selected audio events, or for the pool's selected clips when the pool has focus; each function
has one window, and reopening it raises the existing window with its captured selection. Their Lua works through the
engine API. Closing the document also closes its native window; replacing the project closes all three. Each window
follows its job's progress without waiting on the UI thread, shows failures, and cancels pending work when closed. A new
Analyze or Auto request cancels the previous job and ignores its later results. Statistics analyzes selected events
successively, showing each table as it finishes.

The Spectrum Analyzer takes its window title, title bar, labels, channel names, note names, levels and reference
difference from the string table (`spectrum.*` and `common.*`), as do the native window titles of all three dialogs
([localization.md](localization.md)). Audio > Spectrum Analyzer and Audio > Statistics capture the pool's selected whole
clips, including unused clips, when the pool has focus in the lower zone. The same commands, `audio.spectrumAnalyzer`
and `audio.statistics`, target the pool selection in its own window. They are disabled there without selected clips. In
the project zone they use selected events instead. Analysis creates no events or undo steps; Statistics shows one table
per clip and Spectrum Analyzer shows the first clip. Existing analysis windows keep their captured sources when raised
again.

Audio > Advanced > Detect Silence also opens for the pool's selected clips, including unused ones: the same command,
`audio.detectSilence`, captures them as whole-clip sources, and the dialog analyzes the whole clip with the same
detection settings and the same analysis as for events. Add as Regions is the only result for a clip: Process sends
`clip.addSilenceRegions`, which adds a region of the clip for every non-silent section, as one undo step, the same
regions the event path would add. Strip Silence and Apply Fades need events to split or to give fades, so they stay
disabled when the dialog opened for a pool clip, with a tooltip saying so; they create no events and don't cut the clip.
Several selected clips are processed one by one, or all at once with Process All Selected Clips, with the same settings.

```
#detect-silence-dialog          detect-silence.rml
  #ds-event                     the event's name, and "(1 of 2)" with more than one
  #ds-display.ds-display        a .ds-section per section along the event
  valuefield#ds-open-threshold, #ds-close-threshold, #ds-minimum-open, #ds-minimum-closed, #ds-pre-roll, #ds-post-roll
  #ds-linked                    Linked: the thresholds stay the same
  #ds-sections                  Number of Sections
  #ds-add-regions, #ds-region-name (the clip's name), #ds-auto-number, #ds-strip, #ds-process-all (disabled for one
  event or clip), #ds-apply-fades with #ds-fade-length (ms)
  #ds-analyze, #ds-auto (Auto: every change analyzes), #ds-cancel, #ds-process, #ds-message (why it failed)
#spectrum-analyzer-dialog       spectrum-analyzer.rml
  select#sa-channel             the channel shown, or All Channels (separate curves in theme palette colors)
  slider#sa-zoom                horizontal zoom from 1 to 8; #sa-view scrolls the enlarged graph
  #sa-value                     channel, frequency, note and level under the mouse, and D, the difference to the
                                reference; clip.spectrum's error for a clip whose file can't be read, as #ds-message
                                and the Statistics tables show theirs
  #sa-graph.sa-graph            a .sa-bar[index] per point from -120 dB at the bottom to 0 dB at the top;
                                .reference for the one right-clicked, until a click
  #sa-close
#statistics-dialog              statistics.rml
  #st-tables                    per event its name (.st-name), then .st-row rows of .st-label and a .st-value per
                                channel: Channel (.st-header), Min. and Max. Sample Value, Peak Amplitude, True Peak,
                                DC Offset, Bit Depth, Estimated Pitch, Sample Rate, Average RMS (AES17), Max. RMS;
                                Max. RMS All Channels; Loudness (EBU R 128)
  #st-close
```

Process with Process All Selected Events processes every event that is left at once; without it, the next event
shows with the same settings, as in the reference (p. 606). Notes count C3 as middle C, as the MIDI editors do.
The themes color the sections, the graph and its bars (`tools/skin/generate.py`).

Detect Silence draws each channel's waveform from `media.peaks`, updating when its peaks become ready. The squares at
the left and right adjust Open Threshold and Close Threshold; their heights show the amplitude in the first channel.
Linked and Auto apply to these drags too. Pressing the waveform previews the clip from that frame until release, also
when released outside the waveform; closing the window stops its preview. Preview sets the level from zero to unity.
Mute Gaps plays only the measured sections, leaving the gaps silent without skipping time (`audition.start` with
`sections`, [audition.md](audition.md)). Changing detection settings clears the measured sections and cancels pending
analysis, so Mute Gaps requires Analyze again, or Auto.

The Zoom slider to the right of the waveform and Ctrl/Cmd+wheel enlarge it horizontally from 1 to 16 times. Wheel zoom
keeps the clip position under the pointer in place, within the available scroll range. A scrollbar or the unmodified
wheel scrolls it. Peaks are requested only for the visible clip range, with at most 256 columns per channel; zooming and
scrolling refresh that range. Measured sections share the same timeline and stay unchanged. Threshold handles stay at
the waveform's beginning and end, and preview starts at the clip frame under the pointer, including the scroll offset.
Zoom applies to the captured event or sample-editor range and does not change the analyzed or processed range.

The sample editor's Process section opens all three functions for its event and captures its range, or the event's range
without a selection, independently of the project selection. Detect Silence's Process passes `start` and `end` clip
frames to `event.stripSilence`: both must be supplied together and lie within the event. Audio outside that range stays;
regions use only the measured sections. A sounding section touching a range edge joins the outside audio without a cut
or a new fade there. New fades apply to event edges within the processed range, its boundaries included; outside edges
keep their fades. `event.applySilenceSections` accepts the same bounds, with measured sections inside them. Analysis and
preview can also use clip ranges outside the event.

## Not yet

AIFF layout tags beyond the common ones listed in `src/engine/audiofile/reader.cpp`. Formats without a usable layout
retain the channel-count fallback.

## Checks

- `tests/audiofunctions_ui_tests.cpp`: the Audio menu in the pool's zone and the same commands in its floating window
  analyze a whole unused clip through Statistics and Spectrum Analyzer, independently of the selected project event,
  without changing the project.

- `tests/audiofunctions_ui_tests.cpp`: Detect Silence from the pool's Audio menu opens for the selected clips, analyzes
  the whole clip without editing anything, keeps Strip Silence and Apply Fades disabled with their tooltips, and
  Process adds the regions of the non-silent sections on the clip, one clip after the other and all at once with
  Process All Selected Clips, each as one undo step.

- `tests/audiofunctions_tests.cpp`: `clip.addSilenceRegions` adds a region per non-silent section of whole clips as one
  undo step, with the region numbers running across clips, and undo removes them; `clip.applySilenceRegions` validates
  the measured sections without reading the file and refuses a stale revision; its jobs never apply sections to a
  changed project.
- `tests/audiofunctions_tests.cpp`: FLAC masks including LFE and back-center, case-insensitive names and values, invalid
  values, unassigned channels and the default seven-channel layout; the synthetic `tests/data/surround-lfe.ogg` verifies
  Vorbis LFE exclusion while its true peak is measured, on the channel that LFE has in WAVE's order; a 5.1 Ogg Vorbis and
  a 5.1 AAC file have the loudness of a WAV file with the same speakers.

- `tests/audiofunctions_ui_tests.cpp`: waveform zoom and scroll preserve section counts, scale section geometry and
  preview the frame under the pointer with Mute Gaps; scrollbar clicks do not audition, and threshold handles stay
  aligned with the waveform when zoomed; the zoom slider sits to the right, and Ctrl/Cmd+wheel keeps the frame under the
  pointer in place when zooming in and out. Zoomed and scrolled peaks stay inside the visible range, bounded to 256
  columns per channel.
- `tests/audiofunctions_tests.cpp`: AIFF CHAN chunks with channel descriptions, a bitmap and layout tags weight LFE
  and surrounds; chunks for another channel count or cut short fall back to the default layout.
- `tests/audiofunctions_tests.cpp`: extensible WAV speaker masks override the channel-count defaults, including LFE,
  back-center and front-of-center channels; missing and inconsistent masks fall back without losing true peaks.

- `tests/audiofunctions_tests.cpp`: Strip Silence within a range preserving both outside pieces, adding only the
  measured region, undo and invalid bounds. A continuous tone through both range edges stays unsplit with its original
  outer fades; an interior gap gives only its two bordering edges new fades, with bounded regions and undo/redo.
  Whole-event processing of a tone with a gap replaces the fades at both original edges too.
- `tests/audiofunctions_ui_tests.cpp`: waveform peaks, threshold dragging, Mute Gaps preview and stopping on close; the
  sample editor's three analysis entries using its range independently of the project selection.

- `tests/audiofunctions_ui_tests.cpp`: separate nonmodal windows, reopening an existing function, closing through the
  window system, and project replacement closing every function; held jobs cancel when their native windows close.

- `tests/audiofunctions_tests.cpp`: Detect Silence on tones whose edges are known, with both thresholds, the minimum
  times, pre-roll and post-roll; `clip.detectSilence` in a range and its errors; `event.stripSilence` splitting,
  regions, fades, one undo step, regions alone and its errors; the statistics of reference signals (a sine's levels, RMS
  and pitch, the true peak of a sine at a quarter of the sample rate, DC offset, 16 and 8 bit samples, the highest RMS,
  EBU Tech 3341 and 3342's loudness signals, silence and a range); the spectrum of sines in two channels and of silence;
  all five jobs held at their first progress to check command responsiveness, cancellation, progress and completion;
  Strip Silence refusing results after an edit, undo, event removal or project replacement; missing files and invalid
  measured sections; surround speaker weights and LFE loudness exclusion with true peak retained; fundamental pitch
  beneath louder harmonics, a chord's strongest fundamental (its root when the root is the loudest), independent stereo
  pitches, range selection, silence, DC, white noise and short audio.
- `tests/audiofunctions_ui_tests.cpp` drives the dialogs with `ui::Automation`: Analyze and its sections along the
  event, Add as Regions and Process for the first event, Auto, Linked and the open threshold for the second; Cancel, and
  Process All Selected Events with Apply Fades; the Statistics window's values; the Spectrum Analyzer's bars, the values
  under the mouse, the reference of a right click and D, a click dropping it, the error of a clip whose file can't be
  read, and the channel of a stereo clip that its selector chooses; all three dialogs remaining responsive during held
  analysis jobs and cancelling pending analysis or processing when closed; All Channels with a reference across two
  curves, and zoom preserving that reference.

`tests/localizeddialogs_ui_tests.cpp` audits the Spectrum Analyzer in pseudo mode with a stereo clip: its channel
selector, left and right channel values, All Channels and a reference difference.
