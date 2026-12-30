# Multichannel tracks
Switching channels between mono and stereo, splitting multichannel tracks into mono tracks and merging mono tracks into
multichannel ones (#169, reference manual pp. 208-212). The code is `src/engine/document/multichannel.cpp`, the tests
are in `tests/channelformat_tests.cpp` and `tests/converttracks_ui_tests.cpp`. Formats themselves are in
[channel-formats.md](channel-formats.md).
- **Channel Configuration.** `channel.switchMonoStereo` switches an audio, group or effect channel from mono to stereo
  or back, through `channel.set` with `format`: its input and output stay, so a mono track keeps its mono input bus, and
  a stereo channel's combined panner becomes the balance. It refuses other formats, a transport that records (p. 208)
  and frozen tracks (p. 209). `channel.set` itself still sets any format on any audio channel, as #269 made it. The
  buttons that call it are the track list's `channelConfiguration` control (shown for audio, group and effect tracks by
  default; it shows the channel's count, "1" or "2", and is disabled on other formats) and the mixer fader section's
  button of the same name (p. 209; [track-list.md](track-list.md), [mixer.md](mixer.md)).
- **Multi-Channel to Mono** (`track.splitToMono`). Each channel of a multichannel audio track goes on a mono track below
  it, named after the track and the speaker with `nameFormat` between the two ("Guitar-L" with the default dash). The
  new tracks are `track.duplicate` copies of the source, so they get its channel settings, inserts, sends and
  automation, but their audio parts are their own, not shared copies of the source's; a split stereo track's are
  panned hard left and right, the others' to the center. Each event of the copy plays its channel of the file: the
  file is split into mono WAV files in `Split` in the project's media folder, once per file, also named with
  `nameFormat` between the file's name and the channel's — dash ("take-L.wav", the default), underscore
  ("take_L.wav"), dot ("take.L.wav") or space ("take L.wav"), the same choices as `audioFile.import`'s Name Format
  (#477) — and each clip gets a copy per channel with its fades, regions, hitpoints and warp. A mono file plays on the
  first two tracks as it is (p. 210), and a file with fewer channels than the track has no event on the other tracks.
  When the source track is routed to an output bus, a group or
  an effect channel that has child busses, each new track is routed to its channel's child bus instead of the stereo
  hard left and right or the center pan (p. 210): panned to the center on a mono child bus, hard to its channel's side
  on a stereo one (left for the child's first parent channel, right for its second), and left on the source's output
  where the child bus has more channels.
- **Mono to Multi-Channel** (`track.mergeToMultiChannel`). Mono audio tracks, in the order of the track list, go into
  tracks of `format` (default stereo), as many at a time as it has channels; they must fill it evenly and each group
  must be on one level of the track list. The new track is a copy of the group's topmost track, below the group, so its
  settings are that track's (p. 211), except its pan, which is centered: on a stereo channel it is the balance, which
  would silence a side of tracks panned hard left and right, as a split leaves them. Its name drops the topmost track's
  channel suffix ("Vox-L", "Vox_L", "Vox L" or "Vox (L)" becomes "Vox") or else adds the format ("Drums (stereo)").
  Events of the group on the same lane at the same position (in samples) become one event on that lane of a WAV file in
  `Merge` named after the track (made a file name: "Bass DI/Amp" gives "Bass DI_Amp.wav"), with a channel each, from the
  events' offsets and as long as the longest of them; the volume, mute, fades, volume curve and phase of the new event
  are the topmost one's. Events must be outside audio parts, not warped (musical mode or free warp markers) and without
  [pitch edits](pitch-editing.md) or a Single Voice follow that moves their notes, and the files at one position must
  share a sample rate; a file with several channels gives its first. If the group's tracks are routed to separate
  channels of one output bus through its child busses, the new track gets that bus as its output (p. 212). If the events
  at one position have differing volume envelopes (their volume, volume curve, phase and fades), these are calculated
  into the new file and the new event plays at 0 dB without fades; with them all equal, it carries the topmost one's
  volume, curve, phase and fades and the file keeps the samples as they are (p. 211).
- Both take the source tracks as `tracks` or, without them, every multichannel (split) or mono (merge) audio track that
  isn't frozen, and `source`: `keep` (default), `mute` or `delete` the source tracks, the dialogs' Keep, Mute and Delete
  Source Tracks, or `newProject`, the dialogs' Create New Project (pp. 210, 212): the command then opens a new project,
  without a file, that contains only the resulting tracks and the folders they are in — every other track goes, with
  the clips and media files only they used (`pool.removeUnused`) — as `project.new` does, so its history starts empty
  and the command records no undo step; the files stay where they were written and the new project refers to them until
  it is saved. Each is one undo step made of the commands a client would send (`track.duplicate`, `channel.set`,
  `media.add`, `audioEvent.add`, ...), so it emits their events. The files are written on the command thread, as
  `audioFile.import` splits files, so the project must be saved; a command that fails removes what it wrote, and undo
  keeps the files for redo.
- **Dialogs.** Project > Convert Tracks (pp. 209-212) opens them: the menu items `project.convertSplitToMono` and
  `project.convertMergeToMultiChannel` open `resources/ui/split-to-mono.rml` and
  `resources/ui/merge-to-multichannel.rml`, whose Source Tracks (all multichannel or mono tracks, or the selected ones),
  Options (Keep, Mute or Delete Source Tracks, Create New Project), the split dialog's Split File Name Format (p. 211,
  `nameFormat`, the same choices as the import's Name Format) and the merge dialog's Destination Format (the
  multichannel formats, stereo first) send `track.splitToMono` and `track.mergeToMultiChannel`; a refusal, such as a
  selection that doesn't fill the format, shows in the dialog. Create New Project goes through
  `gnubase.ui.commandUnlessUnsaved`, which asks about the project's unsaved changes first, as File > New Project does
  (`ui::ProjectFiles::unlessUnsaved`), and runs the command only once they are discarded.
- **Not yet:** taking the left side of a stereo input when a track switches to mono (it gets the mixdown of both, as
  every stereo-to-mono conversion does).
