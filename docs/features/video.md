# Video tracks, video events and the video player

Video (#198, reference manual pp. 166, 1526–1542): video tracks with their video events, the playback mapping of the
project position to the video's frames, the video output and player settings, the video player window and Replace Audio
in Video, which embeds a stereo bus mixdown in a copy of a video file. Decoding the pictures themselves needs a codec
library Kuhbeat doesn't have yet, so this describes the model, the commands and the window shell; see "Not yet" below.

## Video tracks and video events in the engine

- **Video tracks** (`type` `video`, p. 166) have no channel, may go into folders, and a project has at most two
  (`g_maxVideoTracks`, p. 1530). `track.add` takes `type` `video` like the other channel-less types and refuses a third
  one. Duplicating a video track copies its video events and respects the limit. Video tracks have Mute, Lock, Show
  Thumbnails and Show Frame Numbers (`showThumbnails`, `showFrameNumbers`), all sent with `track.set` (p. 166); a
  project keeps them. The track list shows them, the default `ui.trackControls` for `video` (`mute`, `lock`,
  `showThumbnails`, `showFrameNumbers`), and the event display draws the track's video events as blocks named after the
  media file ([event-display.md](event-display.md)), which the project window selects and edits as it edits audio
  events. A folder's Mute silences the video tracks inside it as their own Mute buttons would, nested folders included
  (#2726), so a muted video track does not play.
- **Video events** live in `project.videoEvents`: each has an `id`, a `track`, a `position` and `end` (in the track's
  time base, `positionSamples` and `endSamples` in project samples), a `media` file, an `offset` in frames into the
  video and a `lock` (p. 1534: video events can be copied, trimmed and locked; no draw, glue, mute or fades). Video
  events shorter than a sample after a tempo, time base or sample rate change are extended to one sample after their
  position, as cycle markers are, so that saving and loading the project still works. `media.add` reads a movie file's
  video stream header into the pool entry's `video`: `width`, `height`, `frames`, `framesPerSecond` and
  `variableFrameRate`, parsed from AVI (`strh`/`strf`) and MOV/MP4 (`tkhd`/`mdhd`/`stts`) headers by
  `detail::readVideoStream` (`src/engine/audiofile/videoinfo.cpp`). For MOV and MP4 the rate divides all the frames by
  their whole duration, so rounded frame durations such as 33, 33 and 34 ticks at 30 fps read as 30 fps; durations that
  differ by more than rounding mark the rate variable. A file without a readable video stream gets no `video`.
  `media.add` also accepts a video file with no audio stream, as the project's sample rate with 0 channels and length 0.
  `media.relink` reads the video stream of the new file too: it refuses a new file without one while a video event plays
  it, one whose video has fewer frames than an event's offset needs, and one without a video stream for a media file
  that has no audio; an entry with `length` is skipped instead, as for a file without a video. `media.conform` leaves
  out files that a video event plays, and silent video files, since replacing them with a WAV file would lose the
  picture. Video events are saved in the project file (`serialize.cpp`) and rebased with their track.
- **Commands** (all with descriptions and schemas, so MCP and Lua reach them too):
  - `videoEvent.add` (media, track optional: the lowest video track, or a new one when the project has none),
    `position` (default: the cursor), `end` (default: the rest of the video from `offset`) and `offset`. Emits
    `videoEvent.added` (and `track.added` when it added the track) in one undo step.
  - `videoEvent.set` moves an event (also to another video track), trims it, changes its offset or lock
    (`videoEvent.changed`), and emits nothing when nothing changes; `videoEvent.remove` (`videoEvent.removed`).
    `track.remove` and emptying the tracks remove the track's events too.
  - `videoEvent.list` and `project.get` list them (`videoEvents`).
  - `video.list` lists the project's video tracks in track list order from top to bottom and which one plays now
    (`playing`): the lowest video track with video events that is not muted, in itself or in a folder around it (p.
    1530).
  - `video.frameAt` maps a project position (`position` in samples, the cursor by default) to the frame that plays:
    the event covering the position on the playing track, the frame number in the video (`offset` plus the frames the
    position is into the event at the video's own `framesPerSecond`), the video's true `framesPerSecond`, the
    `frameRate` the timecode label counts at by name (the video's own when the project supports it, else the project's,
    p. 1527), and the frame's `timecode` label at that rate. `track`, `event`, `frame`, `framesPerSecond`, `frameRate`
    and `timecode` are null when no video plays at the position: where the playing track has a gap with no event, and
    past the video's last frame.
  - `video.adoptFrameRate` sets the project's frame rate to a video file's (`media`'s `framesPerSecond`, by default
    the first video event's on the upper video track, p. 1529), refused for a rate the project doesn't support and for a
    variable frame rate; emits `project.changed`, `snap.changed` and `history.changed`. `video.frameRateFromVideo`
    returns that frame rate's name without changing the project, with the same refusals.
- **Frame rates** (p. 1527): 23.976, 24, 24.975, 25, 29.97 and 29.97 drop-frame, 30 and 30 drop-frame, 50, 59.94 and
  60. `time::frameRateFor` maps a video's true rate to the project frame rate that counts its frames the same way (29.97
  fps counts at 29.97, not 30); a variable frame rate video is not supported, and `video.adoptFrameRate` refuses one
  even when its average is a supported rate. `time::realRate` gives the rate a frame rate name counts at.
- **Editing in the project window** (p. 1534). Video events are selected, dragged and moved, copied (Alt and a drag),
  trimmed at their lower corners, split (Alt and a click, or the Split tool), locked and deleted as audio events are,
  through the `event.*` commands, which take video events by id: `event.move`, `event.copy`, `event.duplicate`,
  `event.fillLoop`, `event.resize` (normal sizing advances or retreats the `offset` by whole frames and never before
  the video's first frame, and its end stops at the video's last frame or stays where it is if already later; sizing
  that moves contents keeps the end and the offset at the start edge, and moves the offset by the frames the end moves
  at the end edge; sizing that applies time stretch is refused), `event.slip` (moves the `offset` the other way from
  the slip, as audio does, within the video so that the event's end reaches the video's end at most), `event.split`
  (the piece after the cut starts at the frame nearest the cut, so a cut in a frame's second half starts the piece
  with the next frame), `event.remove`, `event.set` (`lock` only: video events can't be muted, renamed, colored, put on
  a lane or inverted in phase), `event.get` (`kind` `video`) and `event.previewResize` (with `videoEvents`). Locked
  events and locked tracks refuse edits, as `videoEvent.*` does. Video events don't glue, group, go to front or back
  or shuffle, and the tools and commands that would do so leave them alone, also in a selection they share with other
  events.
- **Ranges.** The `range.*` commands take video events on a range's video tracks along with the audio events and MIDI
  parts: `range.split`, `range.crop`, `range.delete` and Delete Time, `range.insertSilence`, `range.copy`, `range.cut`
  and Cut Time, `range.paste` and Paste Time (copies keep the event's media and `offset`, and pasting land on a video
  track), `range.move`, `range.fill`, `range.cutHead` and `range.cutTail` cut and move them as they cut and move events,
  in samples, and pasted copies are unlocked with new ids. `range.set` (Mute and Invert Phase on a range) leaves video
  events as they are, since they can't be muted or phase-inverted, and doesn't split them; a locked video event stays
  whole. The range clipboard keeps video events, and the event display's range contents drag, Duplicate, Copy and Paste
  work on video tracks that way.

## Transport: Video Follows Editing

`TransportSettings::videoFollowsEditing` (p. 1534): a user setting (`transport.videoFollowsEditing`), switched by
`transport.set`, `transport.toggle` with `{"setting": "videoFollowsEditing"}` and the Transport menu's Video Follows
Editing item ([main-menu.md](main-menu.md)), and applied and remembered like the other transport modes
([transport-bar.md](transport-bar.md)). It is only stored so far: the editing operations the video follows come later.

## The video output and player settings

`video.get` and `video.set` (reference manual pp. 1531–1533) read and change the video settings, one user setting
`video.settings` (`VideoSettings` in `src/engine/media/video.h`): the active `outputDevice` (`onscreen`), the video
`offsetMs` in milliseconds (how much earlier the video is delivered to make up for the display's delay, saved with the
settings, p. 1532), the `colorSpace` of the output device and `filesColorSpace` of the project's video files (`auto`,
`srgb`, `p3d65` or `none`), whether the player window shows the `timecode` (`showTimecode`) and `timecodePosition` where
(`topLeft`, `topRight`, `bottomLeft`, `bottomRight`), and the window's `playerSize` (`quarter`, `half`, `actual`,
`double`, `fullscreen`) and `playerAspect` (`none`, `internal`, `external`, p. 1533). What isn't given stays.
`video.set` saves the settings file and emits `video.changed` and `settings.changed` with the new values. The output
device that uses `outputDevice`, `offsetMs` and `colorSpace` and the color space conversion come later.
`video.frameRateFromVideo` is the query behind Get Frame Rate from Video: it returns the frame rate name that
`video.adoptFrameRate` would set, without changing the project, and refuses the same videos. The Studio Setup dialog's
Video Player page (reference manual pp. 1531–1532, [studio-setup.md](studio-setup.md)) edits these settings: its Device
and Format rows show the Onscreen Window with its fixed format, Active is checked and disabled, and the page sets Color
Space, Offset (ms), Show Timecode, Position and Video Files Color Space. Apply and OK send what changed with
`video.set`, Cancel drops it, and in the settings window the page applies and follows the settings. The Project Setup
dialog's Get Frame Rate from Video button (p. 1529, [project-setup.md](project-setup.md)) asks
`video.frameRateFromVideo` for the upper video track's first video file's rate, picks it in the Frame Rate list and
relabels the project start and length at that rate, keeping their times; OK sends the new rate, and a typed start or
length, with `project.set` as one undo step and Cancel drops it, and a project without a video event or a variable-rate
video shows the engine's message.

## The video player window

Studio > Video Player (the UI command `window.videoPlayer`, p. 1533) opens the window (`resources/ui/video-player.rml`,
the workspace name `videoPlayer`, [workspaces.md](workspaces.md)); F8 also opens and closes it (p. 1562), and running
the command again closes it. `ui::VideoPlayer` shows the frame of the video that plays at the project cursor — the frame
area, which says that Kuhbeat can't show the picture yet, and the timecode of the frame from `video.frameAt`, shown or
hidden and in the corner the video settings say — following the cursor, the playback position while it plays, and the
project through `history.changed` and `project.reset`, so undo, redo, track changes and relinks show. Its context menu
(right click on the frame area) shows the size and aspect ratio mode that are set, its size items Quarter, Half, Actual
and Double Size run UI commands that send `video.set` with `playerSize` and resize the window every time, also when the
size is already set, and its Aspect Ratio submenu sets `playerAspect` with None, Internal and External (p. 1533).
`AppUi::applyVideoPlayerSize` resizes the window to the playing video's own size at the size mode's scale when the
window opens without saved bounds, and only when a size changes, so an aspect ratio item keeps the size the user dragged
the window to; a reopened window keeps its saved bounds. It restores a maximized window before it sets the size. The Add
Track dialog has a Video page (`Name`, `Count`, [add-track.md](add-track.md)).

## Video export: Replace Audio in Video

`video.replaceAudio` (reference manual pp. 1536-1538) copies one or more video events' media files into MP4 files whose
audio track is a stereo output bus's mixdown, without re-encoding the pictures. `events` names the video events,
`folder` where the copies go, `fileSuffix` what is added to the source file's name before `.mp4`, `channel` the stereo
output bus (default: the main mix), `realTime` renders as `mixdown.export`'s `realTime` does, and `overwrite` allows
replacing existing files. The source must be H.264 video in a MOV or MP4 container (p. 1537); AVI and other codecs are
refused. The project's sample rate must be 44100 or 48000 Hz (p. 1540). Each event's mixdown runs over its project range
`positionSamples` to `endSamples`, through the audio mixdown's own renderer, and is placed in the copy at the event's
`offset` into the video, with silence where the event is trimmed; the output lasts as long as the source video. The
command returns a cancellable job whose result lists each file with its event, media, source video, name, path and the
frames the audio track plays. `detail::replaceMovieAudio` (`src/engine/audiofile/movieexport.cpp`) writes the MP4: it
copies only the video track's samples into a new mdat with new chunk offsets, leaves the track's timecode reference out,
keeps the source's movie time scale with the movie's duration taken from the video track, rounds the new audio's empty
and audio edit durations to that time scale, and adds an MP3 audio track with the LAME delay trimmed; the embedded
audio is MPEG-1 Layer III at 192 kbit/s constant rate until Kuhbeat has an AAC encoder, where the reference uses AAC LC
at 192 kbit/s (p. 1538).

## Not yet

Decoding the pictures, Render New Video File (which re-encodes the video at a chosen resolution, encoder preset and
timecode, pp. 1538-1541), File > Import > Video File... and the thumbnails and frame numbers on the events (p. 166) need
a codec library that isn't in `ext/` yet. The Export Video dialog has the Replace Audio in Video tab only; its Render
New Video File tab comes with that encoder. The aspect ratio mode has no effect on the window yet, Fullscreen Mode needs
a real full screen window, and the video track's inspector (Reveal Video Window, Show Frame Numbers, Show Thumbnails, p.
187) and scrubbing in the player window (p. 1534) come later. The output device that uses the video settings, the offset
and the color space conversion, the editing operations Video Follows Editing follows, and File > Import > Video File...
with its Extract Audio from Video option and preference come later. Extracting the audio of a video file into a WAV file
and audio events is in [file-import.md](file-import.md#audio-from-video-files). Importing and exporting video tracks
(pp. 201, 205) and track versions for video tracks come later. Multiple simultaneous video outputs (#1874) are a
proposal beyond the reference manual's single output and need a maintainer's decision.

## Tests

- `tests/videotrack_tests.cpp`: the frame rate mapping (`frameRateFor`), the video stream headers read from AVI and
  MOV/MP4 files (then none from a wave file), the rate from all MOV/MP4 frame durations and the variable-rate flag with
  `video.adoptFrameRate`'s refusal, `media.add` of a movie with no audio stream, the two-video-track limit and the track
  controls, folder mute silencing a video track, video events added, listed, moved, trimmed, locked, copied with their
  track, moved between tracks and removed, undo and redo of video edits, the playing track and `video.frameAt`'s mapping
  including the video's own rate, gaps on the playing track, frames past the video's end, pull-down rates and timecode
  labels, `video.adoptFrameRate`, `video.frameRateFromVideo` reporting the rate adopt would set without changing the
  project and refusing the same videos, removing tracks with their events, `media.relink` refusing a video too short
  for an event offset and the project still saving and loading, `media.conform` leaving video files out, video events in
  ticks staying at least one sample long through tempo, time base and sample rate changes, `video.get`/`video.set` with
  their events, the Video Follows Editing transport setting, a save/load round trip of video tracks and events, the
  `event.*` commands moving, copying, trimming, sizing with moves contents, slipping, splitting, locking and removing
  video events, with the end stopping at the video's last frame, and the `range.*` commands splitting, deleting, Delete
  Time, Insert Silence, copying, cutting, pasting and moving them, with `range.set` leaving them alone and a locked
  video event staying whole.
- `tests/studiosetup_tests.cpp`: the Video Player page's settings and their refusals, read and changed through
  `video.get` and `video.set`.
- `tests/projectsetup_tests.cpp`: the Get Frame Rate from Video button, its user-facing message without a video event,
  its relabeled start time, a typed start and length kept through the button and the frame rate list, OK applying the
  rate in one undo step and Cancel dropping it.
- `tests/videotrack_ui_tests.cpp`: Studio > Video Player opening and closing the window and its F8 key, Video Follows
  Editing's check mark, the no-picture message, the timecode hidden without Show Timecode and visible in the chosen
  corner, the no-video text while the playing track is muted, undo of `videoEvent.add` showing the no-video text, the
  context menu's checked size and aspect ratio items with its Aspect Ratio submenu, the chosen window size, an aspect
  ratio item keeping it, choosing the same size again after a drag, a reopened window keeping a dragged size, a
  maximized window restored when a size is chosen, the window, its title and its context menu translated in pseudo mode,
  and File > Export > Video opening the Export Video dialog, listing the event's file, updating the resulting file name
  with the suffix, and replacing the audio.
- `tests/videoexport_tests.cpp`: `video.replaceAudio` embedding a stereo bus mixdown in a copy of an H.264 video without
  re-encoding the video, the output's video stream and exact audio length, the embedded audio matching the mixdown, the
  offset and the video's end fitting the audio, an existing file refused without overwrite and replaced with it, a
  source movie time scale of 29970 over two minutes kept, the source video refused as its own target through another
  spelling of its path even with overwrite, an old audio track longer than the pictures dropped with its samples and
  timecode reference and the length taken from the video track, a MOV without a file type box, 64-bit headers, and
  refusals of a non-H.264 video, an AVI file, a non-stereo bus and another sample rate.
- `tests/eventdisplay_tests.cpp`: video events drawn as blocks on the video track named after their non-ASCII media
  file.
- `tests/eventediting_tests.cpp`: video events selected with a click and Ctrl, Select All and Delete taking them along,
  dragging one to move it, Alt and a drag copying it, trimming its start at the lower corner, Alt and a click splitting
  it, locking it, Invert Phase on a selection that also has a video event editing only the audio event, and the range
  actions Insert Silence, Copy, Paste and Delete Time taking video events along. The comp tool moves a split between two
  and brings none to the front.
- `tests/color_tests.cpp`: the color menu coloring the audio event of a selection that also has a video event and
  leaving the video event alone.
- `tests/inspector_tests.cpp`: the info line marking name, mute and Invert Phase unavailable for a video event alone and
  editing only the audio event's name, mute and phase in a selection that also has a video event.
