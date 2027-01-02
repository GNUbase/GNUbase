# Render in place and freeze

Rendering tracks into audio files that play on the timeline (#116, reference manual pp. 219-220, 1471-1477): render in
place puts what a track plays onto a new audio track, freeze plays a rendered file instead of a track's instrument and
plugins. Both render with the offline renderer of the mixdown export ([mixdown.md](mixdown.md)), so a file is
bit-identical to `mixdown.export` of the same channel and range, but for one thing: a mixdown has what still sounds into
the range from before it, as it plays from the project's start (#2860). A render in place starts at its range's start and
leaves that out: with `sourceTracks` `keep`, the default, the source track still plays the earlier events and their
tails, which would be heard twice. With `mute`, `disable` or `remove` the source track no longer plays them, so their
tails into the range are missing from the project then (not done yet). A freeze starts at the project's start.

## Background jobs and track locks

Freeze and render in place use the same background jobs as backups and media conforming (#1794). Each command validates
its request, takes a render snapshot and locks the affected tracks before returning `{job}`. The private renderer works
on the job thread; the command thread remains available to every client. The lock protects rendered input, including the
source track, its inserts, channel settings, intersecting audio events, clips and media, MIDI parts and tracks routed to
a rendered instrument. Commands that change protected input fail atomically with "being rendered", including
transactions and undo/redo. Other tracks and audio events outside the rendered range remain editable, as do track
version names and channel input, MIDI input and input-transformer settings, which only affect live input. The lock check
reuses the edit or undo step's object difference and compares render input only when a relevant object or project-wide
render setting changes. A track being rendered cannot be deleted or moved, and replacing the project is refused until
its track jobs end. Read-only queries and saving remain available.

On completion the job posts its project edit to the command thread: freezing the sources or adding all rendered tracks
and applying the source-track option is one undo step, named "Freeze" or "Render in place", after any edits made
elsewhere while it ran. The render lock is temporary state, outside the project file and undo history. Completion,
failure and cancellation release it; failure and cancellation also remove the files made by the job. `track.renderLocks`
reports active locks and job ids; `track.renderingChanged` announces `{tracks, job, rendering}`. The UI follows these
through the engine API, styles track rows with `.rendering` in each generated theme's RCSS, and shows nonmodal progress
with Cancel. Closing progress also cancels its job, using the backup progress lifecycle. A track job owns its prepared
work and sample leases until it exits, so engine shutdown joins it and releases those leases before destroying the live
audio engine's sample loader.

`track.freeze` and `track.renderInPlace` are command version 2. Their names and parameters stay, but they return `{job}`
immediately. The completed job's `result` keeps the former synchronous result: `{tracks}` for freeze, `{tracks, media,
events}` for render in place. Lua and MCP callers obtain it through `job.get` or `job.finished`; `job.cancel` requests
cancellation. `track.unfreeze` retains its synchronous result. The job-starting commands cannot be nested in
`history.transaction`; each job applies its own single undo step when it completes.

Complete-signal-path rendering follows child destinations through their group/effect parents to the hardware output bus,
including parents reached by sends. Those parents are protected by the render lock, and the rendered track plays into
the final bus rather than back into a child. Child-bus gains remain part of the path; without Master FX, only top-level
bus gains are bypassed. `tests/renderinplace_tests.cpp` compares both complete-path modes with playback sample by sample
and checks parent locks. Connected-channel visibility also follows child-parent edges (`tests/mixerviews_tests.cpp`).

## Render points

`mixdown.export`'s `point` renders channels from inside their strip instead of after the fader and panner (`output`, the
default). The channel's strip (`ChannelStrip`) copies its audio at that point into a buffer of the render
(`PreFaderTap`) in every block, which the export reads after the block: `AudioEngine::m_renderTaps` names the channels
and points while the export renders, and the graph is built again with them before and without them after. Nothing
changes on the audio thread otherwise, and no graph but the export's has a tap.

- `source`: what plays on the channel (its events or instrument, the automation), before the pre section and the
  plugin slots: in the strip that runs the source, the source node's on a channel with slots.
- `inserts`: after the slots, before the strip's other sections unless those are before the slots (gate, compressor, EQ, tools, saturation, limiter or
  maximizer).
- `strip`: after those, before the fader: where pre-fader sends take the audio.
- `fader`: after the fader and the mute, before the panner: where post-fader sends take the audio (`adm.export`'s
  objects, [object-audio.md](object-audio.md)).
- `panner`: after the panner, without the fader and the mute (a mixdown with Channel Settings): the fader node's
  `ChannelFader` pans a copy of the strip's audio into the tap with the panner's gains alone, frame by frame as it pans
  the channel, so pan automation plays in it too.

Files from a point are in the channel's format, so a mono track gives a mono file; from `panner` and `output`, in the
format the panner makes. `tail` renders up to that many seconds after the range, as quick export does: the file ends after the last
sample a 24-bit file doesn't hold as silence, or at the range's end.

## Freeze

- **`track.freeze`** renders each audio track, instrument track and standalone rack return from the project's start to
  the end of its last event or note (on an instrument track or return also those of the tracks that play it through
  their output, a MIDI send or drum sounds with an output of their own) at `inserts`, with a tail of up to 30 s by
  default, into a 32-bit float WAV file named after the track in the `Freeze` folder next to the project file (p. 220), or for a project without a file in the
  folder its recordings go to. The file skips the latency of the path it replaces (the pre-fader slots and pre section
  up to `inserts`, or the instrument up to `source`), so the frozen track plays at the same project positions as before
  freezing. Then the track is frozen: `Track::frozen` holds the file, its sample rate, channels and length, saved in the
  project's GNUbase entry. One undo step.
- **Active instrument outputs** freeze together with their instrument. One offline pass captures the main output and
  every active return to separate files, from the instrument's first project sample through its notes and tail. Include
  Inserts for Instrument Tracks applies to each of those channels. Their faders, pans, EQ, sends, mute and solo remain
  live. Either the instrument or one of its returns can select the whole instrument for freezing or unfreezing. A native
  project saves the individual freeze files along with their output relationships.
- **`includeInserts: false`** (Include Inserts for Instrument Tracks off, p. 992) renders a track instrument or rack
  return at `source`: the file holds the instrument only, and `frozen.inserts` is false. The frozen track then plays its
  pre section, pre-fader slots and post-fader slots on the file, with their automation, so they stay editable and the
  track null-tests against the live render (tested). An audio track's file holds its pre-fader slots in any case, while
  its post-fader slots play after the fader.
- **A frozen track** (`compile` in `rendersnapshot.cpp`) plays its file from the project's start as an audio track's
  event, with the media file and event ids of its channel and track, instead of its events, parts and instrument,
  without its pre-fader plugin slots, its pre section (both only if the file holds them) and auto fades, and without the
  automation of its instrument, MIDI and what the file holds. Its post-fader slots still play after the fader, with
  their automation. Its strip's other sections, fader, pan, mute and sends play as before, with their automation, but
  for the modules of a strip before its pre-fader slots, which the file holds (`frozen.strip`,
  [channel-strip.md](channel-strip.md)) (p. 220: level, panning, EQ and sends can still be changed). Because its file skipped the slots' latency, the frozen
  track null-tests against the live render, sample-aligned, also with plugin latency (#71): the test renders a project
  with a frozen audio track and an instrument track, each with an insert and strip settings, and compares it with the
  live render, before freezing and after unfreezing.
- **The track's delay** (#2930, [playback.md](playback.md)) is in the files: freeze and render in place render the
  events where it plays them. A frozen track then plays its file without the delay and refuses another one
  (`channel.set`), and the tracks that render in place adds have none. A range is where the events play:
  `sourceEvents: mute` mutes, and cuts, those of each rendered track that its delay plays there, a frozen track's too,
  but not the parts of the MIDI tracks that play a rendered instrument. A part whose notes a negative delay holds at the
  project's start is rendered to the end of those. The mute goes by the parts, not by those notes, which keep their
  length: of a range that starts after the project's start it can mute too little or too much of such a part.
- **A frozen track neither monitors nor records** (p. 220: its controls are locked): its input would play past the
  freeze file, and its takes wouldn't play. Nor do the MIDI tracks that play a frozen instrument track or rack return,
  whose notes the freeze file plays (`lockedByFreeze` in `renderinplace.h`). The track list and the inspector disable
  their monitor and record enable buttons, freezing turns them off in the same step, `channel.set` refuses to turn
  them on or to route a MIDI track with them on to a frozen instrument track, the channels of their link groups or
  VCA faders don't pass them on to them, and a project file that has them on loads with them off.
- **`track.unfreeze`** plays the events, instrument and slots again; the freeze files stay, so freezing and
  unfreezing can be undone. The monitor and record enable buttons stay off. `deleteFiles` (Delete Freeze Files,
  p. 993) deletes the files, but not while the unfreeze can be undone. Each file waits for the undo step of its own
  unfreeze: it goes when that step is dropped from the history done (beyond the history's limit), or when the project
  closes (another one opened or made, or the engine shut down) with the step done. Undone and its redo dropped by
  another edit, the step keeps its files, also when that edit is an unfreeze with Keep Freeze Files. A file that a track
  of the project (a duplicate of the track, say) or of the history is still frozen with stays, and so does one that
  the project opened next is frozen with: a revert, or loading the same file again, reuses the freeze file extracted
  from it (tested). A project file saved while the track was frozen keeps the file embedded, or saved without
  `embedMedia` refers to it: then the file stays while the project's file does, or another project file or auto save in
  the project folder or in the folder that the file's `Freeze` is in, as the original's after Save As into another
  folder (#2882).
- **Freeze files move with the project.** The project file refers to them as to its media files: `project.save` copies
  them into the file (into `freeze/`, extracted into the media folder when it loads) unless `embedMedia` is false, and
  then refers to them relative to itself if they are in its folder, so the project's folder can move. Each file goes in
  once, under a name no other one has in any case (`freeze/2-ramp.wav` next to `freeze/Ramp.wav`), since entries are
  looked up in any case and extracted into one folder; one that isn't there when the project is saved is referred to by
  its absolute path, and so is a media file (#1567); the save's `missing` lists it after the media files (#1736), and
  one that the file system can't say is there fails the save. A load extracts over no file that is there with other
  content: the entry goes beside it under a numbered name, and a file with the entry's content already is used as it is.
  Names that differ only in the case of a non-ASCII letter (`Übung.wav` and `übung.wav`) are two entries in the file,
  which the case-insensitive lookup tells apart, but a file system that folds the case of such letters, as those of
  Windows and macOS do by default, reads as one name, so the later one would extract over the earlier. This holds for
  every embedded file, not only freeze files: media files go into `audio/` under names made unique in any case of ASCII
  letters (`audio/<id>-kick.wav` next to `audio/Kick.wav`, #871), so `audio/Übung.wav` and `audio/übung.wav` can both be
  in a file too. The load asks the file system which paths are one file and gives the clash a numbered name of its own
  (`freeze/2-übung.wav` next to `freeze/Übung.wav`, `audio/2-übung.wav` next to `audio/Übung.wav`) there, while a file
  system that keeps the two apart, as those of Linux do by default, extracts both as they are. `project.backup` copies
  each into the backup's `Freeze` folder once. `media.prepareArchive` copies the freeze files from outside the project's
  folder into its `Freeze` folder, each once, and the first save of a project frozen without a file copies them there
  from the folder its recordings go to; both point the tracks at the copies with `track.relinkFreeze`, in the undo step
  that relinks the media (#871).
- Refused for a track that is frozen already, disabled or has nothing to play, and when `mixdown.export` refuses
  (no device, a device at another sample rate than the project).
- Scrubbing a frozen track reads its freeze file; when undo brings back an earlier freeze, it reads that one.

## Render in place

**`track.renderInPlace`** renders each audio and instrument track into a WAV file (32-bit float by default) in the
project's media folder, named after the track or `name`, and puts it as one event (As One Event, p. 1472) on a new audio
track below the track, named after it with "(Rendered)", in its folder, time base and output. One undo step.

- The range is `start` to `end` (a range selection, p. 1474), or from the start of the track's first event or note
  to the end of its last; `tail` adds seconds after it (default 0), or `tailBars` bars (Tail Mode in bars and beats,
  p. 1473): of the time signature where the range ends, at the tempo there and after, so 0.5 is two beats of 4/4.
- `folder` (File Path, p. 1473) renders into that folder, an absolute path, instead of the media folder; it is made if
  it isn't there.
- `mixdown` (Mix down to One Audio File, p. 1473) renders several tracks into one file on one new audio track below
  the first, named `name` or "Mixdown" with "(Rendered)", whose file has the name with the characters that file names
  can't have turned into "_" ("AC/DC: live" writes "AC_DC_ live.wav"): each track renders alone from the start of the earliest range
  to the end of the latest, in 32-bit float, and the job sums the files in the tracks' order into the file, in
  `sampleFormat` (integer formats rounded, without dither), as long as the longest, then removes them. The source
  options apply to every track. It needs `oneEvent`, tracks that play through one output, and processing that isn't
  `dry` (p. 280). The file has the format the tracks' panners put out, which must be the same for all of them: on a
  mono output a stereo track keeps two channels and a mono track has one, so the command refuses them up front
  (tested); complete signal paths all end in the output bus's format, so they mix down whatever their panners put out
  (tested). The new track gets that format by name, as several formats have as many channels: a 5.1.2 bus's file has 8
  like a 7.1 one's (tested, also for `1OA` and `7.1.4`). With `completeSignalPath` the file is the sum of the tracks'
  renders, and the main mix stays as it was with the sources muted (tested). With `channelSettings` one new track can't
  take the fader and pan of several tracks: each track renders at `panner`, after its panner without its fader and mute,
  and the new track gets no settings of its own, centred at 0 dB without sends (tested: the same as the complete signal
  paths with the faders at 0 dB, pan automation included). Nor can it take the slots behind the faders of several
  tracks, so with a plugin in a post-fader slot that is active and not bypassed the command refuses the track up front
  (#3023, tested); the complete signal paths have them in the file. While it renders, the tracks' pans are locked too.
- `mode` (pp. 1472, 1475): `oneEvent` (the default) combines the input into one file; `separateEvents` writes a file per
  audio event, audio part or MIDI part; `blockEvents` combines adjacent or overlapping events and parts into one file
  per block. All files of a source go onto one destination track, in time order, each at its source range's start. Parts
  use their whole boundaries, including silence before or after their notes. Each file renders only its own input,
  including during its tail, so another event cannot play into that tail. A source-track option applies once per source,
  and all destination tracks, files and events belong to the same undo step. MIDI parts feeding the instrument through
  a MIDI output, a MIDI send or drum sounds participate in the grouping, using the same routing check as the render input
  locks.
- `events` optionally selects audio event, audio part and MIDI part ids on the tracks in `tracks`. Only that material
  renders, including where unselected material overlaps it; `start` and `end`, if given, clip the selected ranges. The
  selection must be nonempty, without duplicate or unknown ids, and each requested track must have material in the
  range. Selected events and separate/block modes require unfrozen tracks. Render in the Edit menu passes the event
  display's selection (see In the UI).
- `processing` (p. 1472): `dry` renders at `source`, and the new track gets the channel's plugin slots (copies, with
  the state their plugins had when the render began and the pre-/post-fader divider), strip sections, fader, pan and
  sends; `channelSettings` (the default) renders at `strip`, and the new track gets the fader, pan and sends, and
  copies of the post-fader slots behind its fader (#3023): the file ends before them, and in the file they would play
  before the new track's fader. They are copied as `dry` copies slots, without a split output, side-chain connections
  and automation (tested, also for a frozen track, whose post-fader slots its freeze file leaves out);
  `completeSignalPath` renders the output bus that
  the track's output ends in, through its groups, as the bus plays the track alone: the track's fader and panner, its
  groups, its effect channels and the groups after them, before the bus's fader, in the bus's format, so a mono track
  gives a stereo track on a stereo bus. `completeSignalPathMasterFx` (Complete Signal Path + Master FX, pp. 1473, 1476)
  also renders the master bus settings: the bus's fader, pre section, EQ, strip and inserts (#2911). The private
  render compiles the project with the track soloed alone, without solo defeat, so that the groups and effect channels
  play only what it plays into them, and for `completeSignalPath` with the busses at 0 dB without their sections,
  inserts and automation; the channels that solo silences are left out of it, and side-chain sources of the track are
  heard only by the plugins they key ([mixdown.md](mixdown.md)). The new track has no settings of its own and plays into
  the bus, past the groups and effect channels its file holds already (tested: the files are bit-identical to the main
  mix with the other tracks muted, at 0 dB and at the bus's fader). The notes that other tracks send into a rendered
  instrument through MIDI sends stay in it: a MIDI track that sends into a soloed one is heard, and an instrument track's MIDI send
  plays while solo silences its audio (tested, also for a freeze while soloed). So do the notes that a layered
  instrument's source plays into a rendered layer (tested). While it renders, the groups and effect channels on the
  path, the busses, and the tracks that play into the rendered one with their events and parts are locked too (tested).
- A plugin whose side-chain input the track plays or sends into (#74) is on the complete signal path with its channel,
  whose own events, parts or freeze file stay out of the file and aren't locked. An instrument may let the audio
  through only while a note plays (p. 996), so the notes of a hosted instrument that the audio goes into, directly,
  through other channels or as a side-chain source, are in the file: those of its own parts and of the tracks that play
  it, MIDI tracks too, which solo silences live, also when `events` or `mode` selects the rendered track's events. The
  tracks that play it are locked with their parts (tested).
- A side-chain source of the track's inserts or instrument (pp. 558, 996-997), also one that plays or sends into the
  side-chain input (#74), adds to the file what the plugin makes of it, such as the ducking of a bass by a kick, and
  nothing else (#3008): in a complete signal path render its own outputs and other sends aren't heard, so the kick plays
  once when the rendered track is in the project. A render of some of the track's events (`events`, `mode`) keeps all
  events and parts of the tracks that play into the side-chain input, directly or through other channels, whatever
  `processing` is (tested with each). One exception: a track that also plays the rendered instrument with its notes
  plays only the selected parts, into the side-chain too.
- `sourceTracks` (p. 1473): `keep` (the default), `mute`, `disable` or `remove` the tracks it rendered.
  `hideSourceTracks` (p. 1473) hides them in the project window, unless they are removed, with `trackVisibility.set`,
  whose changes are settings, not undo steps: undoing the render leaves them hidden. `sourceEvents: mute` (p. 1476,
  default `keep`) mutes the selected events and parts in the render's undo step, so it needs `events` or a range.
  For a range, as Mute on a range does (#1910), it follows Range Tool Splits Partly Selected Events
  (`editing.rangeToolSplitsPartlySelectedEvents` when the render starts): on, the events and parts are cut at the
  range's edges and what lies in it is muted (`range.set`); off, every one the range reaches into is muted whole
  (`range.set` with `whole`). Both tested, with their undo.
- Every rendered file skips the latency of its path up to the render point (`source`, `inserts`, `strip`, `panner` or
  the output bus), so the new event lines up with the source on the project timeline (#71, #760): the files null-test
  against the live render with a latency-reporting plugin at each point and mode (`tests/delaycompensation_tests.cpp`).
- The new event holds the global transposition it was rendered with (#1368, [transpose.md](transpose.md)), and gets
  the root key and Global Transpose that a recorded event gets (p. 420): without transpose events the project root
  key, if it has one, and Follow, so that changing the project root key afterwards shifts it by the step from the old
  key; with transpose events no root key and Independent, since following them it would be transposed again (tested).
- Refused for a disabled track; `dry` for a frozen track, whose freeze file is already through the slots that `dry`
  copies onto the new track (unfreeze it first); and the complete signal paths for a muted track, since they go
  through the mute (unmute it; another track's solo doesn't matter, as the render solos the track alone), or for a
  track whose output, through its groups, ends in no output bus (tested). Before the fader, mute and solo don't
  matter. Solo makes the channels it doesn't hear quiet, and the compile leaves out the parts of quiet MIDI tracks
  and turns down the pre-fader sends of quiet channels, which play into the rendered track: so with a channel soloed,
  freezes and renders take what each track plays, and render, from the project compiled without solo
  (`withoutSolo` in `renderinplace.cpp`; tested for MIDI tracks that play an instrument track through their output
  and through a MIDI send, #2287). The editors' solos, which leave notes (Solo Instrument) and audio events (Solo
  Editor) out of the live snapshot, are left out of that compile too, so a freeze or render doesn't depend on them
  (tested for Solo Editor, #146). If a step fails after rendering, the rendered files are removed.

## In the UI

- Edit > Render in Place > Render (with Current Settings) (`track.renderSelected`) and Edit > Freeze/Unfreeze >
  Selected Tracks (with Current Settings) (`track.freezeSelected`). Both use the options of the dialogs below, the user
  settings `render.options` (empty, the commands' defaults, at first), `render.freezeTail` (30 s) and
  `render.freezeInserts` (on); freezing works
  on the selected audio and instrument tracks and unfreezes them when every one is frozen. A frozen track's row has
  `.frozen`.
- Edit > Render in Place > Render Settings... (`track.renderSettings`, pp. 1471-1477) opens Render Selection for
  selected events and parts or a selection range, else Render Tracks (`render-settings.rml`), with Mode, Processing,
  Tail Mode (Bars & Beats is `tailBars`, Seconds `tail`, Off neither; Off at first) and Tail Size, Bit Depth, Use
  Custom Name and Name, File Path (`folder`, empty for the media folder; its button chooses one in a folder dialog),
  for several tracks Mix down to One Audio File (`mixdown`), in Render Tracks Source Tracks and Hide Source Tracks,
  and in Render Selection Source Events. Render saves them in `render.options` and renders. A
  selection never changes its tracks: Render Selection has no Source Tracks and Hide Source Tracks, and Render (with
  Current Settings) leaves out the saved ones for a selection, and the saved Source Events for anything but a
  selection (tested). A mixdown renders one event, so it renders without the saved Mode, and only several
  tracks that don't render dry mix down (pp. 280, 1473): for one track the dialog has no Mix down to One Audio File, and
  under Dry the checkbox is disabled (tested); both leave the saved one out. In Bars & Beats Tail Size goes up to
  16 bars, `tailBars`' limit, in Seconds up to 60 (tested).
- Edit > Freeze/Unfreeze > Selected Tracks... (`track.freezeSelectedSettings`, p. 992), which is also Freeze/Unfreeze
  Selected Tracks in the track list's context menu (pp. 219-220, [track-list.md](track-list.md)), opens Freeze Channel
  Options (`freeze-options.rml`) with Tail Size and Include Inserts for Instrument Tracks for the selected tracks that
  aren't frozen, saves them in `render.freezeTail` and `render.freezeInserts` and freezes them; when every one is frozen
  it opens Unfreeze Channel Options (`unfreeze-options.rml`, p. 993) instead, whose Delete Freeze Files or Keep Freeze
  Files (`render.deleteFreezeFiles`, Keep at first) unfreezes them with `deleteFiles` or without. Selected Tracks
  (with Current Settings) unfreezes with the saved one (tested).
- The **Freeze Channel buttons** (pp. 220, 991-993): the inspector's Basics section (`button[control=freeze]`, on audio
  and instrument tracks) and each mixer strip of an audio or instrument track (`button[control=freeze]` beside its name,
  [inspector.md](inspector.md), [mixer-window.md](mixer-window.md)). Both light up (`.checked`) while the track is frozen.
  A click opens the same Freeze Channel Options or Unfreeze Channel Options dialog as the menu command, for the one
  track: the inspector's for the shown track, the active one whatever else is selected (p. 220), in the project window,
  and the strip's for its own track in the mixer's window.
- The instrument rack's Freeze button uses the same dialogs and progress for track instruments and standalone returns,
  in the docked or floating rack's window, independently of track-list selection
  ([instrument-rack.md](instrument-rack.md)). It follows the track's frozen state and undo. Both types use the same
  routed MIDI sources, render locks, file persistence and unfreeze workflow; `track.renderInPlace` still accepts only
  audio and regular instrument tracks.

- Render renders what the event display selects (pp. 1474-1477): the selected audio events, audio parts and MIDI parts
  on audio and instrument tracks (`events`, each on its own track); without them, the selection range on its audio and
  instrument tracks (`start` and `end`); without that, the selected tracks. It is enabled while any of them is
  selected. Events selected only on other tracks, such as MIDI tracks, render nothing, so that a selection never falls
  back to whole tracks.

Render in place and freeze play through the external effects and instruments that their files hold, in real time through
the audio device (p. 51, `external-hardware.md`).

## Not yet

- Render Tracks for MIDI tracks (pp. 1471, 1474), which Render skips.
- Unload Instruments When Frozen (p. 993) as an option: a frozen track's channel has no instrument in the render
  snapshot, so its built-in instrument isn't made and lets go of its samples in any case.
- Locking a frozen track's events, parts and controls (p. 220); edits of them play once the track is unfrozen.
- Copying the track's automation to the new track.
- A frozen track's pre section and cut filters glide from their old settings over the first block after freezing.

## Tests

`tests/delaycompensation_tests.cpp` checks that mixdown exports, render point taps, render in place and freeze
files skip their path's plugin latency and limiter look-ahead, with the latency reporter plugin, sample-aligned with
the reference and with the unfrozen render.

`tests/renderinplace_tests.cpp` checks the rendered audio, source options, freeze persistence, unfreeze and undo. Its
background-job tests hold jobs at progress while another client edits: protected edits and transactions are refused,
unrelated edits and events outside the range succeed, completion adds one undo step, and cancellation or failure unlocks
without a project change. The mixdown snapshot test edits and removes the exported source while the job runs and
compares the result with the starting audio. An instrument track frozen without its inserts null-tests against the live
render, plays its slot on the freeze file and keeps `inserts` in the project file; a frozen track with pre- and
post-fader slots bakes the pre-fader slot into the freeze file and keeps playing the post-fader slot and its automation
after the fader, and dry render in place keeps the copied slots' divider; Mute Source Events and Hide Source Tracks are
checked with their undo, Mute Source Events of a range with Range Tool Splits Partly Selected Events on and off. An
unfreeze with `deleteFiles` keeps its file while it can be undone and after an undo whose redo was dropped, also by an
unfreeze that keeps its files, deletes it once the step is dropped from the history, on closing deletes the files of the
done unfreezes only, keeps the file of a reverted project, and deletes its file when the engine shuts down. A tail in
bars is as long as the same tail in seconds in 4/4 and follows a 3/4 signature, a folder of its own that isn't there yet
gets the file, and a mixdown is the sum of the tracks' complete signal paths, on one track, without the tracks' own
files, in float32 and in int24 within its rounding, and named after its name made a file name; with Channel Settings, it
holds the pans, not the faders and mutes, and its track is centred at 0 dB without sends. A complete signal path through
a group with an insert and an effect channel, with another track in the group, is bit-identical to the main mix with
that track muted and the bus at 0 dB, and with + Master FX at the bus's fader; its new track plays into the bus.
`tests/tracklist_tests.cpp` renders a selected MIDI part, a selection range and, with neither, the selected track
through the Edit menu's Render, and checks that the render and freeze dialogs' options reach the commands, are saved for
the commands with current settings, and leave a selection's tracks as they are; Unfreeze Channel Options' Delete Freeze
Files reaches the unfreeze and is saved, and Render Selection of a range mutes what it reaches into; Tail Mode in bars,
a File Path chosen in the folder dialog and Mix down to One Audio File render one file there, Dry disables the mixdown,
Off renders without the saved tail, one track renders without the mixdown, and the dialog closes with the track list
that opened it. `tests/inspector_tests.cpp` and `tests/mixerwindow_tests.cpp` check the Freeze Channel buttons of the
inspector and the mixer strips: there only on audio and instrument tracks, opening the freeze and unfreeze dialogs for
their one track — in the mixer's window for a strip —, and lit while the track is frozen. `tests/mixdown_ui_tests.cpp`
uses the real app's automation API to check the rendering state class, progress and Cancel for all three background
render commands.

A shutdown regression in `tests/renderinplace_tests.cpp` stops command posting during an active multi-track freeze or
render in place, checking that the job releases sample leases before the live loader is destroyed and removes its
partial files.

The follow-up regressions in `tests/renderinplace_tests.cpp` check the completed undo names, version renaming and live
input changes during a render, and refusal of undo and redo that would change a locked track's pre gain, preserving both
project and history. They also check that newly routed MIDI and newly inserted plugins remain protected.
`tests/theme_tests.cpp` checks the rendering-state style in every generated theme.

The selection regressions in `tests/renderinplace_tests.cpp` check separate files and adjacent blocks on one destination
track, their positions and audio, distinct file names, source disabling and removal, undo/redo, exclusion of overlapping
unselected audio and MIDI parts, full MIDI part boundaries, later events excluded from tails, and invalid selections
rejected before a job starts. They also null-test separate dry renders with their copied effects and check that a
failure in the second file removes the first without an edit or remaining locks. Outside Windows, a save with a freeze
file in a folder that cannot be searched must fail without changing the existing project file or leaving a `.saving`
file. The UI regression in `tests/projectfiles_tests.cpp` checks that Save, Save As and Save New Version name media and
freeze files in the missing-files notice. A MIDI send regression compares separate files and overlapping blocks with
direct MIDI routing, checking that the send parts get their files and remain audible in a combined block.

`tests/instrumentrack_ui_tests.cpp` checks the rack's freeze and unfreeze entry point at compact window sizes in Debug
and Release, including cancellation, the inserts option, the target track, dialog ownership and checked state with undo.

The standalone-return freeze regressions also cover routed MIDI outputs and sends, the later send note and its release
tail, source monitor/record flags, protected input edits during a held job, cancellation without document/history
changes or leftover files, saved-project restoration and undo/redo. The null tests with and without inserts run for both
instrument types.

`tests/instrumenthosting_tests.cpp` also freezes three active outputs of a hosted track and of a standalone rack
instrument, with Include Inserts on and off. It checks the three files, compares frozen playback and solos with the live
instrument, and checks return mute, save/load, unfreeze from a return and undo.
