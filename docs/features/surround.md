# Surround mixing

3D formats and the surround panner (#188, reference manual pp. 808–836) and Ambisonics (#190, pp. 855–869). The formats
and their conversion are in [channel-formats.md](channel-formats.md), the fader and the stereo panners in
[mixer.md](mixer.md).

## In the engine

- **Formats** (pp. 809–810). `5.0.2`, `5.1.2`, `5.0.4`, `5.1.4`, `7.0.2`, `7.1.2`, `7.0.4` and `7.1.4` are the 2D
  formats with two (Tsl, Tsr) or four (Tfl, Tfr, Tbl, Tbr) top channels after the others. `1OA`, `2OA` and `3OA` are
  Ambisonics of the first to third order, with 4, 9 and 16 components in AmbiX (ACN order, SN3D; p. 855). Busses, audio,
  group and effect channels take them by name; `channels` alone never picks one.
- **The room** (`src/engine/document/surroundpan.h`). A box from -1 to 1 from left to right (`pan`), from the rear to
  the front (`front`) and from the bottom to the top (`height`, 0 is ear level), with the listener in the middle and the
  speakers on its walls: L, C and R in front, Sl and Sr at the sides, Ls, Rs and Cs behind, the top speakers above them.
- **The surround panner.** `pannerFor` gives a mono or stereo channel the surround panner (`Panner::Surround`) wherever
  its destination is wider than stereo. The channel's node then puts out the destination's format
  (`RenderChannel::panned`), which post-fader slots, direct routing, meters and exports from `panner` and `output` get.
  Its settings are the channel's `surround` object in `channel.set`; the position from left to right is `pan`:

  | Key | Range | Default | |
  |---|---|---|---|
  | `front` | -1 to 1 | 1 | Rear-Front Pan |
  | `height` | -1 to 1 | 0 | Bottom-Top Pan: 1 is the top speakers alone; below 0 counts only in Ambisonics |
  | `width` | 0 to 100 % | 100 | Signal Width: how far apart a stereo channel's sides are |
  | `rotation` | -180 to 180° | 0 | Rotate Signal: turns the sides clockwise around the position |
  | `centerDistribution` | 0 to 100 % | 0 | how much of C comes from L and R instead (p. 827) |
  | `frontDivergence`, `sideDivergence`, `rearDivergence`, `heightDivergence` | 0 to 100 % | 0 | how evenly the source
  spreads over the front speakers, over front and rear, over the rear speakers and over bottom and top (pp. 827–828) |
  | `lfe` | 0 to 100 % | 0 | the LFE channel's level, all source channels in equal parts |
  | `sourceSize` | 0 to 100 % | 0 | Ambisonics: how diffuse the source is (p. 857) |

  So a mono channel starts on C and a stereo one on L and R, as without a panner.
- **Pan law** (p. 814). Between two neighbors the source is shared with constant power, first between bottom and top,
  then between the rows from the rear to the front, then in each row from left to right; every setting keeps the power
  over all speakers but LFE at 1. The project's pan law doesn't apply. Positions outside of the room play on its wall.
  `panBypass` plays mono channels in front and stereo ones on L and R.
- **Automation.** The settings are parameters of the channel strip (`strip` targets with the ids 80 to 90,
  `StripParameter::SurroundFront` and on), so `parameter.list`, automation lanes, quick controls, write automation and
  `channel.set` treat them as the others. `parameter.list` has them only on a channel with the surround panner; busses
  have none. They belong to the pan where that is a choice of its own: link groups that link the pan, mixer snapshots,
  render in place, resetting mixer channels, and pasting channel settings, which leaves the pan alone. The fader applies
  them with its volume,
  gliding frame by frame, so nothing depends on the block size.
- **Ambisonics.** On an Ambisonics destination the panner encodes the source in its direction in the room. On the walls
  it has its full direction; towards the listener that fades, and in the middle only the omnidirectional component is
  left. Conversions (`ambisonicsGains`) encode wider channels speaker by speaker where the speakers are in the room, LFE
  without a direction, and decode a sound field for mono, stereo and every surround and 3D format: directions all around
  the sphere are decoded with max-rE weights and panned onto the speakers as the panner does, at the power a source has
  on average over all directions. Orders meet component by component. So an Ambisonics group channel on a stereo output
  is heard decoded without a plugin; its LFE stays silent.
- **Ambisonics Rotator** (`builtin:ambisonicsRotator`). An insert effect that turns the sound field as it is heard with
  the head turned by yaw, pitch and roll (pp. 860–862), all automatable, gliding over 256 frames. Each order's
  components
  turn into each other exactly. The effect goes by the number of audio channels: it also turns the other formats with 4
  or 9
  (quadro, LRCS, LRC+LFE, LRS+LFE, 5.0.4 and 7.0.2), and passes those with any other number unchanged.
- **Exports** (p. 836). Mixdowns write these formats into one interleaved file (WAV and AIFF; FLAC and Ogg Vorbis have
  at
  most 8 channels) or one file per channel, named after the speaker or the component (`ACN0` and on).
- **Persistence.** GNUbase's entry in the project file has the formats and the panner's settings; `project.xml` only has
  the channel count.

## In the app

- **Panner** (`resources/styles/mixer.rcss`). A strip whose channel has the surround panner is `.surround`: beside the
  pan knob it shows a second one from the rear to the front (`.mixer-pan-front`), instead of the combined panner's.
- **Surround Pan section** (`.mixer-surround`, `section="surround"`). A knob for each of the panner's other settings, in
  the mixers' strips (hidden until the mixer's layout setup shows it) and in the channel settings window. It is gone on
  strips without the surround panner.
- **The panner's views** (`src/ui/pannerview.h`, `resources/styles/panner.rcss`, reference manual pp. 815-829). A
  `<panner>` element shows the room from the top (`view="top"`) or from the rear (`view="rear"`), with the destination's
  speaker buttons around it and the source's handle(s): one for a mono channel, its two sides around the position for a
  stereo one, sized by the height in the top view and by the distance to the rear in the rear view. Dragging the handle,
  or clicking in the room, places the source there, as one undo step per press, and sends `channel.set`'s `pan` and
  `surround`'s `front` (top view) or `height` (rear view, or a middle-button drag in the top view). While dragging,
  Shift
  scales the movement down, Ctrl/Cmd restricts it to the horizontal, Ctrl/Cmd+Shift to the vertical, Alt/Opt to a
  diagonal, and the `restriction` attribute, which the panner window's buttons set, does the same without a key. In
  `overview` mode the view zooms out and shows handles outside the room with a line to where they play on its wall. The
  panner window's Orbit Center puts the source at the angle its knob shows around the room's center, Counter Shot turns
  it by 180 degrees, and Radius scales its distance from the center.
- **Miniature views** (p. 820). At the top of a `.surround` strip's fader section in the mixers and the channel settings
  window (`panner.mixer-panner-view`), and in the inspector's Surround Pan section (`panner.inspector-panner`, the
  `section="surround"` section, available where the channel has the surround panner). A double click on a miniature
  opens the panner's window (p. 815): `AppUi::openPanner` shows `resources/ui/panner.rml` in its own window, with the
  top and rear views and the movement restriction, overview, extended display, orbit, counter shot and radius controls.
- **Speaker buttons** (p. 829). Around every pan area, one per destination speaker, lit by its state: click solos the
  speaker, Ctrl/Cmd-click solos it alone, Shift-click mutes it, Alt/Opt-click disables it, and all go through
  `channel.set`'s `speakerStates`. They cannot be automated.
- **Audio Connections** offers the formats for input and output busses, and for child busses those narrower than their
  parent.

## Not yet

Signal depth and height, tilting, elevation on/off and the elevation patterns (pp. 819-820, 828-829); panning surround
and 3D channels, and the panner on sends and cue sends; choosing the channel panner (pp. 831-833); the format
converter's panel and levels, its low-pass filter and Lt/Rt encoding, and its use as an insert effect (pp. 831-836);
joystick control (p. 831); positioning the left and right channels of a stereo source independently in the pan area
(p. 823, which needs per-side positions in the engine's panner, not just width and rotation). In Ambisonics: the fourth
order, field size, FuMa, binaural decoding with head-related transfer functions, head tracking and its window,
head-locked signals and the decoder's focus (pp. 858-869).

## Checks

- `tests/surround_tests.cpp`: the top channels' downmix; a source on and between speakers, alone and with constant power
  over every setting; width, rotation, center distribution, divergence and LFE; the panner window's soloed, muted and
  disabled speakers, at constant power where one is disabled; Ambisonics encoding in ACN and SN3D, decoding for 5.1,
  stereo and mono by order, and rotation; the panner through the engine on 5.1, 7.1.4 and 3OA busses; its bypass; its
  parameters, automation without steps and gliding changes; undo, saving, linking and refused values; the speaker states
  through `channel.set`, undone, saved, linked with the pan and refused where there is no panner; interleaved and split
  exports of 7.1.4; and the Ambisonics Rotator on a group channel.

- `tests/channelformat_tests.cpp`: every speaker format converts to every other without losing a channel.

- `tests/mixerwindow_tests.cpp`: the panner's knobs and the Surround Pan section on a strip that moves between a stereo
  and a 5.1 output; the panner's miniature on a `.surround` strip, a drag in it, its speaker buttons' solo, mute and
  disable, and a double click opening the panner's window, which shows the room and follows the channel.
