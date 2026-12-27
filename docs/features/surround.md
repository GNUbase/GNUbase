# Surround mixing

3D formats and the surround panner (#188, reference manual pp. 808–836) and Ambisonics (#190, pp. 855–869). The formats
and their conversion are in [channel-formats.md](channel-formats.md), the fader and the stereo panners in
[mixer.md](mixer.md).

## In the engine

- **Formats** (pp. 809–810, 855). `5.0.2`, `5.1.2`, `5.0.4`, `5.1.4`, `7.0.2`, `7.1.2`, `7.0.4` and `7.1.4` are the 2D
  formats with two (Tsl, Tsr) or four (Tfl, Tfr, Tbl, Tbr) top channels after the others. `1OA`, `2OA`, `3OA` and
  `4OA` are Ambisonics of the first to fourth order, with 4, 9, 16 and 25 components in AmbiX (ACN order, SN3D; p.
  855). Busses, audio, group and effect channels take them by name; `channels` alone never picks one. Formats have at
  most 25 channels: the channel strip's processors, the plugin slots' bypass delays, the meters and audio files handle
  all 25.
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
  | `frontDivergence`, `sideDivergence`, `rearDivergence`, `heightDivergence` | 0 to 100 % | 0 | how evenly the source spreads over the front speakers, over front and rear, over the rear speakers and over bottom and top (pp. 827–828) |
  | `lfe` | 0 to 100 % | 0 | the LFE channel's level, all source channels in equal parts |
  | `sourceSize` | 0 to 100 % | 0 | Ambisonics: how diffuse the source is (p. 857) |

  The Ambisonics decoder's settings are in the same `surround` object, on an Ambisonics channel that plays into a
  speaker destination (pp. 858–861):

  | Key | Range | Default | |
  |---|---|---|---|
  | `decoderFlipLeftRight`, `decoderFlipFrontBack`, `decoderFlipTopBottom` | false, true | false | mirror the sound field left/right, front/back or top/bottom |
  | `decoderLfe` | 0 to 100 % | 0 | the LFE output's gain, from the 80 Hz low-passed mean of the non-LFE outputs |
  | `decoderOutput` | -24 to 24 dB | 0 | the output gain |
  | `decoderFrontFocus` | false, true | false | Front Focus: emphasizes a sector around the axis |
  | `decoderOffFocus` | -60 to 0 dB | -6 | the gain of directions outside the sector |
  | `decoderSize` | 0 to 180° | 90 | the sector's half angle |
  | `decoderFollowHead` | false, true | false | Focus follows head tracking: its sector points where the listener faces |
  | `decoderAzimuth`, `decoderElevation` | -180 to 180°, -90 to 90° | 0°, 0° | the sector's axis, used while `decoderFollowHead` is off; azimuth 0 is the front and positive turns right |
  | `decoderHeadTracking` | false, true | false | turns the sound field by the head tracking orientation ([head-tracking.md](head-tracking.md)) |
  | `decoderYaw`, `decoderPitch`, `decoderRoll` | -180 to 180° | 0° | turns the sound field by these angles while `decoderHeadTracking` is off |

  So a mono channel starts on C and a stereo one on L and R, as without a panner.
- **Pan law** (p. 814). Between two neighbors the source is shared with constant power, first between bottom and top,
  then between the rows from the rear to the front, then in each row from left to right; every setting keeps the power
  over all speakers but LFE at 1. The project's pan law doesn't apply. Positions outside of the room play on its wall.
  `panBypass` plays mono channels in front and stereo ones on L and R.
- **Automation.** The settings are parameters of the channel strip (`strip` targets with the ids 80 to 101,
  `StripParameter::SurroundFront` and on), so `parameter.list`, automation lanes, quick controls, write automation and
  `channel.set` treat them as the others. `parameter.list` has the panner's on a channel with the surround panner and
  the decoder's on a channel that decodes Ambisonics; busses have none. They belong to the pan where that is a choice of
  its own: link groups that link the pan, mixer snapshots, render in place, resetting mixer channels, and pasting
  channel settings, which leaves the pan alone. The fader applies them with its volume, gliding frame by frame, so
  nothing depends on the block size.
- **Ambisonics.** On an Ambisonics destination the panner encodes the source in its direction in the room. On the walls
  it has its full direction; towards the listener that fades, and in the middle only the omnidirectional component is
  left. Conversions (`ambisonicsGains`) encode wider channels speaker by speaker where the speakers are in the room, LFE
  without a direction, and decode a sound field for mono, stereo and every surround and 3D format: directions all around
  the sphere are decoded with max-rE weights and panned onto the speakers as the panner does, at the power a source has
  on average over all directions. Orders meet component by component. So an Ambisonics group channel on a stereo output
  is heard decoded without a plugin; its LFE stays silent.
- **Ambisonics decoder** (`Panner::Decoder`). An Ambisonics channel that plays into a speaker destination decodes there,
  in its node after the strip and before the destination's conversion: the fields are decoded by `ambisonicsGains` with
  their max-rE weights, then the decoder's flips mirror the components by their axis parity, its Front Focus weights the
  sound field's directions before decoding (1 inside the sector and Off-Focus outside, projected onto the components of
  every order), its head tracking or its yaw, pitch and roll turn the sound field (pp. 860–861), its output gain scales
  them, and its LFE output is the low-passed mean of the non-LFE outputs. A flip's sign, Front Focus's mix and the turn
  glide along their parameter ramps, and the powers, angles, focus matrix and rotation matrix are kept until a decoder
  setting moves; they are worked out only when one of their settings changes and glide after it. The head tracking
  orientation comes from [head-tracking.md](head-tracking.md), and Follow Head points the Focus sector where the
  listener faces. The settings are parameters of the channel strip (ids 91 to 105), so automation, quick controls,
  write automation and `channel.set` treat them as the others, and `parameter.list` has them for the channel only
  while it decodes. The decoded output's format is the destination's, so a group channel with `4OA` plays into a
  stereo or 5.1 bus, and its post-fader slots run in the destination's format.
- **Ambisonics Converter** (`builtin:ambisonicsConverter`). An insert effect that converts an Ambisonics channel between
  FuMa and AmbiX (p. 869): its Direction chooses FuMa to AmbiX or AmbiX to FuMa, the FuMa channel order and maxN
  weighting (with W at -3 dB) apply to the first to third orders, and the fourth order passes unchanged. It goes by the
  number of audio channels, like the rotator.
- **Ambisonics Rotator** (`builtin:ambisonicsRotator`). An insert effect that turns the sound field as it is heard with
  the head turned by yaw, pitch and roll (pp. 860–862), all automatable, gliding over 256 frames. Each order's
  components turn into each other exactly. The effect goes by the number of audio channels: it also turns the other
  formats with 4 or 9 (quadro, LRCS, LRC+LFE, LRS+LFE, 5.0.4 and 7.0.2), and passes those with any other number
  unchanged.
- **Exports** (p. 836). Mixdowns write these formats into one interleaved file (WAV and AIFF; FLAC and Ogg Vorbis have at
  most 8 channels) or one file per channel, named after the speaker or the component (`ACN0` and on).
- **Persistence.** GNUbase's entry in the project file has the formats and the panner's settings; `project.xml` only has
  the channel count.

## In the app

- **Panner** (`resources/styles/mixer.rcss`). A strip whose channel has the surround panner is `.surround`: beside the
  pan knob it shows a second one from the rear to the front (`.mixer-pan-front`), instead of the combined panner's.
- **Surround Pan section** (`.mixer-surround`, `section="surround"`). A knob for each of the panner's other settings, in
  the mixers' strips (hidden until the mixer's layout setup shows it) and in the channel settings window. It is gone on
  strips without the surround panner.
- **Ambisonics Decoder section** (`.mixer-decoder`, `section="decoder"`). The decoder's switches and knobs, on strips of
  channels that decode an Ambisonics source into a speaker destination, in the same places as the Surround Pan section.
- **Audio Connections** offers the formats for input and output busses, and for child busses those narrower than their
  parent.

## Not yet

The panner's window and miniature views with the room from the top and the rear, orbit, counter shot, independent sides,
overview and movement restrictions (pp. 815–827); signal depth and height, tilting and elevation patterns; soloing,
muting and disabling speakers (p. 829); panning surround channels; the surround panner on sends; the format converter's
panel and levels, and its use as an insert effect (pp. 831–836). In Ambisonics: field size and distance in the panner
(p. 857), binaural decoding with head-related transfer functions, built in and from SOFA files, the Head Tracking
window's UI and tracking devices other than the OSC server, head-locked signals, the Control Room's automatic decoder
and the decoder as an insert effect, and remote control of a 360-degree video player (pp. 858–869).

## Checks

- `tests/surround_tests.cpp`: the top channels' downmix; a source on and between speakers, alone and with constant power
  over every setting; width, rotation, center distribution, divergence and LFE; Ambisonics encoding in ACN and SN3D up
  to the fourth order, conversion between AmbiX and FuMa with each maxN weight measured over the sphere, decoding for
  5.1, stereo and mono by order, and rotation; the panner through the engine on 5.1, 7.1.4 and 3OA busses; its bypass;
  its parameters, automation without steps and gliding changes; undo, saving, linking and refused values; interleaved
  and split exports of 7.1.4; the Ambisonics Rotator and Converter on group channels; the Ambisonics decoder's flips,
  gain, LFE also across a graph change, Front Focus's weighting of directions on stereo and 5.1, also with a small
  sector and smooth azimuth steps, the facing direction Follow Head uses, yaw, pitch and roll turning the sound field,
  head tracking turning it and Follow Head's sector, a yaw glide, gliding switches and listed parameters; and
  25-component fourth-order Ambisonics
  through the strip's low cut, limiter and meter, a bypassed plugin's delay, and an export imported again onto a 4OA
  track.
- `tests/channelformat_tests.cpp`: every speaker format converts to every other without losing a channel.
- `tests/mixerwindow_tests.cpp`: the panner's knobs and the Surround Pan section on a strip that moves between a stereo
  and a 5.1 output, and the Ambisonics Decoder section on an Ambisonics strip.
