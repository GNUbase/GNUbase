# Video tracks, video events and the video player

Video (#198, reference manual pp. 166, 1526–1542): video tracks with their video events, the playback mapping of the
project position to the video's frames, the video output and player settings, and the video player window. Decoding
the pictures themselves needs a codec library GNUbase doesn't have yet, so this describes the model, the commands and
the window shell; see "Not yet" below.

## Video tracks and video events in the engine

- **Video tracks** (`type` `video`, p. 166) have no channel, may go into folders, and a project has at most two
  (`g_maxVideoTracks`, p. 1530). `track.add` takes `type` `video` like the other channel-less types and refuses a third
  one. Duplicating a video track copies its video events and respects the limit. The track list shows Mute, Lock, Show
  Thumbnails and Show Frame Numbers for them (p. 166), the default `ui.trackControls` for `video` (`mute`, `lock`,
  `showThumbnails`, `showFrameNumbers`), all sent with `track.set`; the event display draws the track's video events as
  blocks named after the media file ([event-display.md](event-display.md)).
- **Video events** live in `project.videoEvents`: each has an `id`, a `track`, a `position` and `end` (in the track's
  time base, `positionSamples` and `endSamples` in project samples), a `media` file, an `offset` in frames into the
  video and a `lock` (p. 1534: video events can be copied, trimmed and locked; no draw, glue, mute or fades).
  `media.add` reads a movie file's video stream header into the pool entry's `video`: `width`, `height`, `frames` and
  `framesPerSecond`, parsed from AVI (`strh`/`strf`) and MOV/MP4 (`tkhd`/`mdhd`/`stts`) headers by
  `detail::readVideoStream` (`src/engine/audiofile/videoinfo.cpp`); a file without a readable video stream gets no
  `video`. `media.relink` reads the video stream of the new file too. Video events are saved in the project file
  (`serialize.cpp`) and rebased with their track.
- **Commands** (all with descriptions and schemas, so MCP and Lua reach them too):
  - `videoEvent.add` (media, track optional: the lowest video track, or a new one when the project has none),
    `position` (default: the cursor), `end` (default: the whole video from the position) and `offset`. Emits
    `videoEvent.added` (and `track.added` when it added the track) in one undo step.
  - `videoEvent.set` moves an event (also to another video track), trims it, changes its offset or lock
    (`videoEvent.changed`), and emits nothing when nothing changes; `videoEvent.remove` (`videoEvent.removed`).
    `track.remove` and emptying the tracks remove the track's events too.
  - `videoEvent.list` and `project.get` list them (`videoEvents`).
  - `video.list` lists the project's video tracks in track list order from top to bottom and which one plays now
    (`playing`): the lowest unmuted video track with video events (p. 1530).
  - `video.frameAt` maps a project position (`position` in samples, the cursor by default) to the frame that plays:
    the event covering the position on the playing track, the frame number in the video (`offset` plus the frames the
    position is into the event), the video's true `framesPerSecond`, the `frameRate` the frames are counted at by
    name (the video's own when the project supports it, else the project's, p. 1527), and the frame's `timecode` label
    at that rate. `track`, `event`, `frame`, `framesPerSecond`, `frameRate` and `timecode` are null when no video plays
    at the position.
  - `video.adoptFrameRate` sets the project's frame rate to a video file's (`media`'s `framesPerSecond`, by default the
    first video event's on the upper video track, p. 1529), refused for a rate the project doesn't support; emits
    `project.changed`, `snap.changed` and `history.changed`.
- **Frame rates** (p. 1527): 23.976, 24, 24.975, 25, 29.97 and 29.97 drop-frame, 30 and 30 drop-frame, 50, 59.94 and
  60. `time::frameRateFor` maps a video's true rate to the project frame rate that counts its frames the same way
  (29.97 fps counts at 29.97, not 30); a variable frame rate video is not supported. `time::realRate` gives the rate a
  frame rate name counts at.

## Transport: Video Follows Editing

`TransportSettings::videoFollowsEditing` (p. 1534): while it is on, the video follows editing operations. It is a user
setting (`transport.videoFollowsEditing`), switched by `transport.set`, `transport.toggle` with
`{"setting": "videoFollowsEditing"}` and the Transport menu's Video Follows Editing item
([main-menu.md](main-menu.md)), and applied and remembered like the other transport modes
([transport-bar.md](transport-bar.md)).

## The video output and player settings

`video.get` and `video.set` (reference manual pp. 1531–1533) read and change the video settings, one user setting
`video.settings` (`VideoSettings` in `src/engine/media/video.h`): the active `outputDevice` (`onscreen`), the video
`offsetMs` in milliseconds (how much earlier the video is delivered to make up for the display's delay, saved with the
settings, p. 1532), the `colorSpace` of the output device and `filesColorSpace` of the project's video files (`auto`,
`srgb`, `p3d65` or `none`), whether the player window shows the `timecode` (`showTimecode`) and `timecodePosition` where
(`topLeft`, `topRight`, `bottomLeft`, `bottomRight`), and the window's `playerSize` (`quarter`, `half`, `actual`,
`double`, `fullscreen`) and `playerAspect` (`none`, `internal`, `external`, p. 1533). What isn't given stays.
`video.set` saves the settings file and emits `video.changed` and `settings.changed` with the new values.

## The video player window

Studio > Video Player (the UI command `window.videoPlayer`, p. 1533) opens the window (`resources/ui/video-player.rml`,
the workspace name `videoPlayer`, [workspaces.md](workspaces.md)); running the command again closes it.
`ui::VideoPlayer` shows the frame of the video that plays at the project cursor — the frame area where the decoded
picture will go, and the timecode of the frame from `video.frameAt`, shown or hidden and in the corner the video
settings say — following the cursor and, while it plays, the playback position. Its context menu (right click on the
frame area) sets the window's size and aspect ratio mode by running `video.set` with `playerSize` and `playerAspect`;
`AppUi::applyVideoPlayerSize` resizes the window to the playing video's own size at the size mode's scale, and maximizes
it for `fullscreen`. The Add Track dialog has a Video page (`Name`, `Count`, [add-track.md](add-track.md)).

## Not yet

Decoding the pictures, video export with the audio mixdown, extracting audio from video, File > Import > Video File...
and the thumbnails and frame numbers on the events (p. 166) need a codec library that isn't in `ext/` yet. Studio
Setup's Video Player page, Project Setup's Get Frame Rate from Video button, dragging, copying and trimming video
events in the project window, and track versions for video tracks come later. Multiple simultaneous video outputs
(#1874) are a proposal beyond the reference manual's single output and need a maintainer's decision.

## Tests

- `tests/videotrack_tests.cpp`: the frame rate mapping (`frameRateFor`), the video stream headers read from AVI and
  MOV/MP4 files (and none from a wave file or a damaged one), the two-video-track limit and the track controls, video
  events added, listed, moved, trimmed, locked, copied with their track and removed, the
  playing track and `video.frameAt`'s mapping including pull-down rates and timecode labels, `video.adoptFrameRate`,
  removing tracks with their events, `video.get`/`video.set` with their events, the Video Follows Editing transport
  setting, and a save/load round trip of video tracks and events.
- `tests/videotrack_ui_tests.cpp`: on the fake window system, the Studio and Transport menu items, the video player
  window opened and closed with `window.videoPlayer`, the timecode it shows for the frame at the cursor, and its
  context menu setting the video settings.
