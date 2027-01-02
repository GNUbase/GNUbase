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
  | `depth` | 0 to 100 % | 0 | Signal Depth: how far apart a stereo channel's sides are from the rear to the front (pp. 817, 828) |
  | `signalHeight` | 0 to 100 % | 0 | Signal Height: how far apart a stereo channel's sides are from the bottom to the top (p. 820) |
  | `tiltY` | -90 to 90° | 0 | Tilt Signal around Y-Axis: turns the sides around the source's rear-front axis, the right one up for a positive angle (p. 819) |
  | `tiltX` | -90 to 90° | 0 | Tilt Signal around X-Axis: turns them around its left-right axis, the front one up for a positive angle (p. 819) |
  | `elevation` | false, true | true | Elevation On/Off: off plays the source at the bottom, whatever `height` and its automation say; the height itself stays (p. 820) |

  A stereo channel's sides sit at opposite corners of the box those scale controls open around its position, `width`,
  `depth` and `signalHeight` from 0 (both in one spot) to 100 % (as far apart as the room is wide, deep and high); a
  mono channel is a point and keeps its place whatever they say. `rotation` turns that box around the source's z-axis,
  then `tiltY` and `tiltX` turn it around its own y- and x-axes. At their defaults the settings leave the sides where
  `width` and `rotation` put them.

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
  | `decoderHeadphones` | false, true | false | Headphones mode: binaural decoding with the built-in HRTF set on a stereo destination |

  So a mono channel starts on C and a stereo one on L and R, as without a panner.
- **Pan law** (p. 814). Between two neighbors the source is shared with constant power, first between bottom and top,
  then between the rows from the rear to the front, then in each row from left to right; every setting keeps the power
  over all speakers but LFE at 1. The project's pan law doesn't apply. Positions outside of the room play on its wall.
  `panBypass` plays mono channels in front and stereo ones on L and R.
- **Surround panners on sends and cue sends.** A mono or stereo send or cue send whose destination is wider than stereo
  has the surround panner, with the same settings in its own `surround` object (left-right is the send's `pan`; without
  settings a mono send starts on C and a stereo one on L and R). Its node puts out the destination's format, so the
  destination adds it directly; sends from wider channels are converted as before. Its destination's speakers are
  soloed, muted and disabled on their own, in its `speakerStates` (p. 829). A linked send panner follows the channel's
  pan values, surround settings, speaker states and bypass; a channel without the surround panner gives its linked sends
  only its pan and bypass. The reference has no panner on a cue send: where the formats differ it puts its format
  converter in place of the cue send panner (p. 831), so the panner there is Kuhbeat's own addition. The pan, the
  surround settings and a change of the speakers' states glide over 5 ms, kept across graph rebuilds.
- **Object Mode** (pp. 853-854). A channel whose track is the source track of an ADM object has the Object Mode's
  settings in the same `surround` object: `objectZones`, the active speaker zones (at least one of `front`, `rear`,
  `left` and `right`; all by default), which name the four walls of the room as seen from above; `speakerSnap` (default
  false), which plays each source on the closest active speaker at full power; and `objectSize` (0 to 100 %, default
  0), which spreads the source's power from its point towards an even share of the active speakers and is off while
  `speakerSnap` is on. Speakers outside the active zones are left out of the panning; LFE is not in a zone and keeps
  its level. They apply only while the track is an object's source track; otherwise the saved values stay for the next
  time and the channel plays without them. They reach the fader as strip parameter events (ids 107 to 109), so changes
  apply while playing, and their gains glide over 5 ms. `channel.set` refuses an empty `objectZones` list.
- **Format converter** (pp. 831-836, `src/engine/document/formatconverter.h`). Where a channel is wider than its
  destination, the converter takes the place of its panner: `pannerFor` gives it `Panner::Converter`, so its node puts
  out the destination's format and the channel's other speakers are silent, and the graph adds it without converting.
  A stereo channel into a mono destination keeps its panner (p. 831), and sends keep the graph's conversion. A cue
  send of a channel wider than its cue mix gets the converter of its own (p. 831): it plays after the cue send's gain,
  from the channel's format into the cue mix's, with its own filters' states. `formatConverterGains` folds with
  `conversionGains` and scales by the settings, so a project that changes none of them folds as the tables did, gain for
  gain. What does change is that the channel's output is now as wide as its destination, where the graph converted at
  the destination's own node before: so a 5.1 track on a stereo bus has a stereo PostPanner meter, gives its post-fader
  plugins stereo where it gave them 5.1, sends post-fader side-chain sources stereo, and exports as stereo from its
  `output` (p. 835). The settings are the channel's `converter` in `channel.set` (and its `cueSends`') and in the
  project file; they stay where the channel has no converter, for the next destination that needs one. The settings
  belong to the pan: a link group that links the pan moves a channel's levels by as much as the channel's moved,
  stopping at their ends, and takes its switches and the speaker states the change names as the channel has them now,
  with `absolute` taking them all as they are (p. 460).
  | Key | Range | Default | |
  |---|---|---|---|
  | `centerLevel`, `lfeLevel`, `surroundLevel`, `sideLevel`, `topLevel` | -144 to 12 dB | 0 | Center Level, LFE Fader Level, Surround Level, Side Level and Top Level: the channels a downmix folds (p. 834) |
  | `gain` | -144 to 12 dB | 0 | Global Gain Level: every output channel |
  | `inputs`, `outputs` | `{solo: [...], mute: [...]}`, by speaker name | empty | the Input and Output sections' solo and mute; muted channels don't play, and while any is soloed, only the soloed ones |
  | `soloFront`, `soloSurround`, `soloSide`, `soloTop`, `soloLfe` | false, true | false | the center section's Solo Channel buttons: they solo the channels of that kind at the input and the output, the front ones being L, R and C |
  | `listenToCenter` | false, true | false | Listen to Solo Channels on Center Channel: what plays goes to C, or in equal parts to L and R where the destination has no C |
  | `listenSurroundFront` | false, true | false | Listen to Surround Channels on Front Channels: the surround and side channels alone, each on the front speaker of its side at -6.02 dB, as the Control Room's listen folds them |
  | `lfeLowPass`, `ltRt`, `ltRtPhaseShift` | false, true | false | the low-pass on the LFE channel, the Lt/Rt matrix encoding of a 5.1 mix into stereo and its 90-degree phase shift, which goes with the encoding and only from 5.1 into stereo, from `src/engine/audio/downmix.h`, as the Control Room's downmix presets have them (p. 834); switching `ltRt` on sets `surroundLevel` to -1.2 dB unless the change gives one |

  Soloing and muting happen in the gains, so they cost nothing while the audio plays; a graph whose gains changed glides
  from the last ones over 5 ms, which the channel's state keeps, so that dragging a level doesn't crackle. The low-pass
  and the phase shift filter the LFE and the front and surround channels before the downmix, with states that stay while
  their format and the sample rate stay, and their all-pass branches add no latency, so the delay compensation has none
  to make up for.
  The levels and the switches are not automatable yet, and the converter has no insert effect of its own yet: it is
  the panner's stand-in.
- **Channel Panner** (pp. 831-833, `ChannelPanner` in `src/engine/document/channelformat.h`). The panner's miniature
  opens a submenu that picks the panner: the one the channel's routing gives it, the default (`"panner"`), or the
  format converter (`"converter"`), in `channel.set`'s `channelPanner` and saved with the channel, as the reference's
  Channel Panner submenu offers its panner plug-ins. The choice is there where the routing gives the channel a panner of
  its own and the converter could take its place (`channelPannerChoosable`): a mono or stereo channel whose destination
  is wider than stereo, which the reference's table of mono and stereo tracks into a surround or 3D destination lists
  as the panner and its format converter (p. 832). Elsewhere the routing decides, as its table does: a channel wider
  than its destination has the converter (p. 835), mono and stereo among themselves keep their panners (p. 831), and
  Ambisonics decodes. A choice stays where the channel's destination makes it not apply, for the next one that does,
  as the converter's settings do; `channelPannerFor` reads it wherever the channel's panner does, in the graph, the
  parameters the channel offers, the joystick and an ADM object's bed. It is part of the pan, so resetting the mixer
  channels and mixer snapshots take it along, and pasting channel settings leaves it alone. The submenu is on the
  miniature in the mixer (p. 831), on the send and cue send miniatures, and on the Surround Pan section's miniature in
  the inspector; where a channel plays the converter, its name takes the miniature's place there too, so the submenu
  stays reachable and a double click on the name opens the converter's panel (pp. 833-835).
- **Automation.** The settings are parameters of the channel strip (`strip` targets with the ids 80 to 106,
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
  glide along their parameter ramps or over 5 ms for a head tracking orientation change, and the powers, angles, focus
  matrix and rotation matrix are kept until a decoder setting moves; they are worked out only when one of their settings
  changes and glide after it from the identity. The head tracking orientation comes from
  [head-tracking.md](head-tracking.md), and Follow Head points the Focus sector where the listener faces. The settings
  are parameters of the channel strip (ids 91 to 106), so automation, quick controls, write automation and `channel.set`
  treat them as the others, and `parameter.list` has them for the channel only while it decodes. The decoded output's
  format is the destination's, so a group channel with `4OA` plays into a stereo or 5.1 bus, and its post-fader slots
  run in the destination's format.
- **Binaural decoding** (`decoderHeadphones`, pp. 858-861). In Headphones mode a stereo destination's two outputs carry
  the binaural signals for the left and the right ear instead of the two speakers' decoding: the decoder's flips, Front
  Focus and its head tracking or yaw, pitch and roll turn apply first, then every Ambisonics component is convolved with
  a filter for each ear, and the output gain and fader apply as in Speakers mode. The filters come from the built-in
  head-related transfer function set (`src/engine/audio/hrtf.h`), derived from the SADIE II Database's KU100
  measurements (Apache-2.0, [third-party.md](../third-party.md), `resources/hrtf/README.md`): a 26-point Lebedev grid of
  virtual loudspeakers for each Ambisonics order, with max-rE weights, normalized to an average power of 1 over the
  sphere, 256 taps at 48 kHz and resampled to the project's sample rate with the sample-rate converter when the graph is
  built. A source on the left is louder on the left ear and one on the right on the right ear; with the head turned, the
  field turns before the convolution, so a source in front of the turned head is heard in front. On a mono or wider
  destination the decoder keeps decoding to its speakers. The built-in set is in Git LFS; the filters are computed off
  the audio thread and the convolution's delay lines belong to the graph: a graph whose filters have the same components
  and taps takes the previous graph's lines over, so the sound goes on across a graph change, and any other gets its
  own, so the graph still playing keeps its lines. The convolution sums in sixteen fixed partial sums in a loop over the
  lanes, so it vectorizes on every compiler and gives the same result everywhere. While the decoder plays, the delay
  lines take every frame, so they hold the sound that played before the switch when Headphones glides over 5 ms: the
  speakers' decode fades into the binaural one with the switch's value, so the switch neither clicks nor drops out, and
  processing allocates nothing.
- **Ambisonics Converter** (`builtin:ambisonicsConverter`). An insert effect that converts an Ambisonics channel between
  FuMa and AmbiX (p. 869): its Direction chooses FuMa to AmbiX or AmbiX to FuMa, the FuMa channel order and maxN
  weighting (with W at -3 dB) apply to the first to third orders, and the fourth order passes unchanged. It goes by the
  number of audio channels, like the rotator.
- **Ambisonics Rotator** (`builtin:ambisonicsRotator`). An insert effect that turns the sound field as it is heard with
  the head turned by yaw, pitch and roll (pp. 860–862), all automatable, gliding over 256 frames. Each order's
  components turn into each other exactly. The effect goes by the number of audio channels: it also turns the other
  formats with 4 or 9 (quadro, LRCS, LRC+LFE, LRS+LFE, 5.0.4 and 7.0.2), and passes those with any other number
  unchanged.
- **Exports** (p. 836). Mixdowns write these formats into one interleaved file (WAV and AIFF; FLAC and Ogg Vorbis have
  at most 8 channels) or one file per channel, named after the speaker or the component (`ACN0` and on). Exports and
  renders in place have the head tracking at zero, so the field is unturned there
  ([head-tracking.md](head-tracking.md)).
- **Persistence.** GNUbase's entry in the project file has the formats and the panner's settings; `project.xml` only has
  the channel count.

## In the app

- **Panner** (`resources/styles/mixer.rcss`). A strip whose channel has the surround panner is `.surround`: beside the
  pan knob it shows a second one from the rear to the front (`.mixer-pan-front`), instead of the combined panner's.
- **Surround Pan section** (`.mixer-surround`, `section="surround"`). A knob for each of the panner's other settings
  and the Elevation switch, in rows of three, in the mixers' strips (hidden until the mixer's layout setup shows it)
  and in the channel settings window. It is gone on strips without the surround panner.
- **Ambisonics Decoder section** (`.mixer-decoder`, `section="decoder"`). The decoder's switches and knobs, including
  the Headphones switch for binaural decoding (p. 859), on strips of channels that decode an Ambisonics source into a
  speaker destination, in the same places as the Surround Pan section.
- **The panner's views** (`src/ui/pannerview.h`, `resources/styles/panner.rcss`, reference manual pp. 815-829). A
  `<panner>` element shows the room from the top (`view="top"`) or from the rear (`view="rear"`), the latter with the
  floor at the bottom and the top speakers at the top of a speaker format, with the destination's speaker buttons
  around the room in the panner window and the inspector's miniature and the source's handle(s): the position handle
  always, and for a stereo channel its two sides around it, sized by the height in the top view and by the distance to
  the rear in the rear view. The speaker buttons sit in a margin around the room, with bottom and top speakers side by
  side and LFE outside the room; Ambisonics and the mixers' miniatures have no speaker buttons, and their room fills
  the view. On a speaker destination a height below 0 shows the floor, and a middle-button drag stops there. In a full
  view a click in the room places the source, while in a miniature the first Drag starts moving, so that a double
  click opening the panner's window leaves the source where it is. Dragging, or clicking in a full view, sends
  `channel.set`'s `pan` and `surround`'s `front` (top view) or `height` (rear view), or with the middle button
  `height` in the top view and `front` in the rear view, as one undo step per press. While dragging, Shift scales the
  movement down, Ctrl/Cmd restricts it to the horizontal, Ctrl/Cmd+Shift to the vertical, Alt/Opt to the diagonal from
  bottom left to top right, and Alt/Opt+Shift to the other; the restriction applies to the press too and to the
  source's previous position. The `restriction` attribute, which the panner window's buttons set, does the same
  without a key; its sixth button, Position Left/Right Channels Independently (p. 823), is such a mode: while it is
  on, a press anywhere in the top view of a full view moves the nearer of a stereo source's side handles, and the
  other side stays where it is, so that the center, the Signal Width and the Rotate Signal follow from the two points,
  as one undo step. In every other mode, and always in the miniatures, a press moves the whole source, so that the
  default settings' sides in the two front corners don't take a press meant for the source, and a click there places
  it. A side's drag takes the restrictions and the fine movement from the side's own position, not from the center's.
  Ctrl/Cmd+Alt/Opt+Shift drags the source from its current position wherever the mouse is (Jump to Positioning
  Handle). In `overview` mode the view zooms out and shows handles outside the room with a line to where
  they play on its wall, and a mark for each side that plays elsewhere. The panner window's Orbit Center puts the
  source at the angle its knob shows around the room's center and, for a stereo source, turns its sides with it;
  Counter Shot turns it by 180 degrees, and Radius sets its distance from the center.
- **Channel Panner submenu** (pp. 820, 831-833). A right click on the panner's miniature, or on its pan controls, in
  the mixers and the channel settings window offers the Channel Panner submenu: Surround Panner, which is the panner
  the routing gives, and Format Converter. It is there on a mono or stereo strip whose destination is wider than
  stereo, where the engine offers the choice, and its entries show which one the channel plays; a click sends
  `channel.set`'s `channelPanner`, as one undo step. The strip's other panner entries stay for a stereo channel.
- **Format Converter panel** (`resources/ui/formatconverter.rml`, pp. 833-835). A double click on the Format Converter's
  name, which a strip shows in the panner's place wherever the channel plays the converter, opens its panel in a window
  of its own: the routing's converter where the channel is wider than its destination (p. 835), and the one a channel
  chose where the routing offers the choice. Its top names the channel whose converter the window shows, which a
  second double click gives another channel. The Input and the Output section, hidden until their buttons show them,
  hold a button per channel of the channel's format and of its destination's, which solo it (Ctrl/Cmd solos it alone,
  Shift mutes it) (p. 836). The center section has the input and the output channel configuration, a button for each
  Solo Channel kind (front, surround, side, top and LFE), the two listens, a knob for each level, the low-pass filter,
  the Lt/Rt encoding and its phase shift, and Reset Parameters, which Alt/Opt-click resets. A knob without a channel of
  its kind in the channel's format is disabled, as are Lt/Rt and its phase shift where the conversion isn't a 5.1 mix
  into stereo, the phase shift also while the encoding is off. Every click and every drag are one undo step of
  `channel.set`'s `converter`, named `undo.changeFormatConverter` in the user's language, as the panner's steps are
  `undo.panInSurround`. It takes each change from `channel.changed` and from `channel.set`'s own answer, the channel
  that command returns, so a click builds on the one before it also before the engine answered, and no read of the
  project follows each step of a drag. A project read adds what a change of the converter never moves: the channel's
  destination, its format and the name of the track it plays.
- **Miniature views** (p. 820). At the top of a `.surround` strip's fader section in the mixers and the channel settings
  window (`panner.mixer-panner-view`), and in the inspector's Surround Pan section (`panner.inspector-panner`, the
  `section="surround"` section, available where the channel has the surround panner). The mixers' and the channel
  settings window's miniatures have no speaker buttons (p. 821); the inspector's miniature does. A double click on a
  miniature opens the panner's window (p. 815), but not on a speaker button, where two clicks solo, mute or disable the
  speaker: `AppUi::openPanner` shows `resources/ui/panner.rml` in its own window, with the top and rear views and the
  movement restriction, overview, extended display, orbit, counter shot and radius controls, a knob for the pan and
  each of the panner's settings (pp. 816-820), Elevation On/Off beside them, Reset Parameters, which Alt/Opt-click
  resets in one undo step (p. 816), and Bypass Effect (p. 821). The knobs without effect are disabled from the
  channel's format and its destination: Signal Width, Signal Depth, Signal Height, Rotate Signal and the two tilts on
  a mono channel, Signal Depth and Signal Height without rear speakers, Bottom-Top Pan and Height Divergence without
  top speakers, Bottom-Top Pan while elevation is off (p. 820), LFE Level
  without LFE, Source Size on a speaker destination, and Center Distribution, the divergences and LFE Level in
  Ambisonics (pp. 816-818); the extended display hides Bottom-Top Pan, the scale controls, the tilts, Elevation and
  Height Divergence along with the rear view
  (pp. 815, 818-820). The movement restriction's buttons light the one whose modifier key is held (p. 824): Ctrl/Cmd
  lights Horizontal, with Shift Vertical, Alt/Opt Diagonal and with Shift the other diagonal, and Shift alone scales
  the movement down without a button of its own while Ctrl/Cmd+Alt/Opt+Shift, Jump to Positioning Handle, names none
  and leaves the chosen one lit, as `restrict` applies the chosen one then. The window keeps only
  its channel and destination, fills the views and the knobs when the project was read or changed or the channel's
  output changes, and follows the automation's pan and surround values as the mixer's miniatures do.
- **Mute, Solo, Read, Write and the level meters** (p. 821). Above the panner window's views, whatever the window shows:
  Mute and Solo send `channel.set`'s `mute` and `solo` of the channel the window belongs to, and Read and Write are that
  channel's track's — R switches every lane of the track's reading in one undo step as its track list's R does, W its
  write enable, which punches a running pass out (pp. 871-872). W shows that the track writes while one of its lanes
  runs a pass, as the track list's W does: `automation.writing` and the window's `automation.get` name the lanes, and
  a click then sends `automation.punchOut` for the track and leaves the write enable on. R is disabled while the track
  has no lane, and W on a channel without a track. A level meter per channel of the channel's format shows the level
  it plays at, on the channel meters' scale, falling back by `meter.fallback`, through the UI's one meter reader
  ([metering.md](metering.md)); none shows while the channel has no surround panner, as the buttons don't, and the
  reader stops reading the channel then.
- **Send panners** (pp. 556, 831). A send or cue send whose destination gives it the surround panner has a miniature of
  the room from the top in its row (`panner.send-panner-view`): the send's in the Sends section while Panning is on, the
  cue send's in the Cue Sends section. `Mixer::showSendPanners` makes it when the destination calls for it and removes
  it again, so that other sends cost nothing. The pan knob beside it stays; the balance and combined controls go, as
  they have no effect there. It drags as the strip's miniature does, in one undo step, and sends `pan` and `surround` in
  `channel.set`'s `sends` or `cueSends`. A double click on it, not on a speaker button, opens the panner's window for
  the send (`ui::PannerSource`), which names the track and the send over the views and has everything but Bypass, a
  channel's own, and the Object Mode. While the send's panner is linked to the channel's, the miniature and the window
  show the channel's position, also as its automation plays, and can't be changed.
- **Joystick** (p. 831, [joystick.md](joystick.md)). While its trigger is held, a connected joystick moves the channel
  that was focused when the trigger was pressed: its surround panner's left-right pan and rear-front pan through
  `joystick.input`, one undo step per trigger press, and the focus changing meanwhile keeps it on that channel; the
  Studio Setup page Joysticks deactivates it.
- **Speaker buttons** (p. 829). Around the pan area in the panner window and the inspector's miniature, one per
  destination speaker, lit by its state: click solos the speaker, Ctrl/Cmd-click solos it alone, Shift-click mutes it,
  Alt/Opt-click disables it, and all go through `channel.set`'s `speakerStates`, sending only the flag the click
  changes. They cannot be automated. A disabled speaker is left out of the panning, so its share goes to the others at
  constant power; solo and mute only silence the other speakers. A click glides the gains it changes over 5 ms, on the
  channel's panner as on a send's or a cue send's and on a linked send that takes its channel's change, kept across the
  graph rebuild that it builds, so nothing clicks while audio plays. Bypass leaves out the panner's states too, and
  Ambisonics has no speaker buttons and ignores the states.
- **Object Mode panel** (pp. 853-854). While the channel's track is the source track of an ADM object, the panner window
  shows Select Object Zone with a toggle for each speaker zone, Speaker Snap and Object Size, which is disabled while
  Speaker Snap is on. The last active zone can't be switched off. The top view and the inspector's miniature show the
  active zones as small squares around the room; the mixer's miniatures use the same view. Removing the object from
  the structure leaves Object Mode.
- **Audio Connections** offers the formats for input and output busses, and for child busses those narrower than their
  parent.

## Not yet

Moving a source out of the pan area in the views (p. 822; overview mode shows positions outside the room that automation
or the engine sets, but a drag stops at the walls); the elevation patterns (pp. 819, 828-829), whose patterns the manual
names but whose curves it leaves to the elevation modes it cites; panning surround and 3D channels, and so the Channel
Panner submenu's entries for a surround or 3D channel on a wider destination (pp. 832-833); the format converter's
automation, its presets and its use as an insert effect with a format of its own per slot (pp. 831-836), and its panel
for a cue send's converter. In Ambisonics: field size and distance in the panner (p. 857), binaural decoding from SOFA
files and the decoder's other HRTF modes (pp. 860-861), the fourth order at 192 kHz, which needs more than one core with
MSVC and Clang and which partitioned convolution would solve, tracking devices other than the OSC server and the Head
Tracking window's Rescan Connected Devices, Keep Inactive Devices Initialized and Enable Head Tracking, head-locked
signals, the Control Room's automatic decoder and the decoder as an insert effect, and remote control of a 360-degree
video player (pp. 858-869); automating the Object Mode's settings (the manual does not exclude it).

## Checks

- `tests/surround_tests.cpp`: the top channels' downmix; a source on and between speakers, alone and with constant power
  over every setting; width, rotation, center distribution, divergence and LFE; the scale controls' and the tilts'
  spreading of a stereo source's sides, which a mono source ignores, and Elevation off playing at the bottom on a
  speaker destination and in Ambisonics; the panner window's soloed, muted and
  disabled speakers, including a source moving across the middle with C disabled, solo and mute that keep the others'
  level, and Ambisonics ignoring the states; Ambisonics encoding in ACN and SN3D up to the fourth order, conversion
  between AmbiX and FuMa with each maxN weight measured over the sphere, decoding for 5.1, stereo and mono by order, and
  rotation; the panner through the engine on 5.1, 7.1.4 and 3OA busses; its bypass, which leaves out the speaker states
  too; its parameters, automation without steps and gliding changes; undo, saving, linking and refused values; the
  speaker states through `channel.set`, undone, saved, linked with the pan by the flags given and refused where there is
  no panner, and gliding the gains over 5 ms when they change while it plays; the Object Mode's speaker zones, Speaker
  Snap and Object Size on the gains, through `channel.set`, undone,
  saved, refused as an empty list and shaping the output only on an object's source track, also after the object is
  removed and undone, and their gains gliding over 5 ms while Object Size is dragged and a snapped position moves;
  interleaved and split exports of 7.1.4; the Ambisonics Rotator and Converter on group channels; the Ambisonics
  decoder's flips, gain, LFE also across a graph change, Front Focus's weighting of directions on stereo and 5.1, also
  with a small sector and smooth azimuth steps, the facing direction Follow Head uses, yaw, pitch and roll turning the
  sound field, head tracking turning it and Follow Head's sector, the first turn starting from no rotation, a yaw, head
  tracking and Follow Head glide, gliding switches, exports left unturned and listed parameters; its Headphones mode
  decoding binaurally on a stereo destination, with left and right sources on their ears, Flip L/R swapping them, output
  gain, a centered front and fourth order, a yaw of 90 degrees turning the front to one ear, on wider destinations
  keeping the speakers' decode; the Headphones switch gliding without a click or a gap, the channel's order switched
  while it plays on a device, delay lines for 1OA at 192 kHz not used for 3OA at 48 kHz, and the built-in HRTF filters
  for every order and sample rate with the same response at 44.1, 48 and 96 kHz up to 16 kHz; a `[benchmark]` test
  reporting the convolution's real-time cost; and 25-component fourth-order Ambisonics through the strip's low cut,
  limiter and meter, a bypassed plugin's delay, and an export imported again onto a 4OA track.
  - `tests/formatconverter_tests.cpp`: the converter's defaults are the downmix tables gain for gain, for every pair of
  speaker formats, and it takes the place of the panner exactly where a wider channel reaches a narrower one; its
  levels, its input and output solo and mute, its solo buttons, its listens and the Lt/Rt matrix shape the downmix; the
  low-pass on the LFE channel and the phase shift of the surround channels; a 5.1 track's downmix on a stereo output
  through the engine, the same on both sides bit for bit, with a lowered center level and a muted right side; and the
  settings saved with the channel and a cue send, undone, refused out of range, and kept where the channel has no
  converter; the Channel Panner submenu's names, the pairs that offer the choice and those that don't, and what each
  choice gives, including one that doesn't apply to the destination; a stereo track on a 5.1 main mix that plays its
  surround panner, whose L and R speakers the converter chosen plays the two sides on instead, 6 dB down by its global
  gain where the panner plays them at unity, its parameters gone from `parameter.list`, the choice as one undo step,
  refused under another name, taking the surround panner's parameters with it, and its saving with the channel. The
  settings and the choice follow a linked group's pan, the levels by as much as the channel's moved and the switches and
  the named speaker states as it has them now, whole with `absolute`, and a group that doesn't link the pan leaves them
  alone.
- `tests/formatconverterui_tests.cpp`: the panel that a double click on the converter's name in the panner's place
  opens, the channel's name at its top, its input and output configurations, its Input and Output sections hidden
  until their buttons show them and a button per channel there, its six levels at 0 dB, the knobs and switches
  disabled from the channel's format and from the conversion, an input channel's solo, solo alone and mute as one
  undo step each, two clicks on two channels with no step between them with both soloed at the end, the Solo Channel
  buttons, the listens, a level drag and Reset Parameters as one undo step each, a 5.1 track on the stereo main mix,
  whose name in the panner's place opens the panel with Lt/Rt enabled, whose phase shift waits for the encoding and
  whose encoding sets the surround level to -1.2 dB and leaves it there when it goes off again, the window closed
  before the engine answered a click, which takes nothing of the panel it ended, and the panel with both sections
  open in pseudo mode, which shows no untranslated text.
- `tests/channelformat_tests.cpp`: every speaker format converts to every other without losing a channel.
- `tests/mixerfunctions_tests.cpp`, `tests/mixersnapshots_tests.cpp`, `tests/channelsettings_tests.cpp` and
  `tests/renderinplace_tests.cpp`: speaker states reset with the mixer channels, recalled with the pan in mixer
  snapshots, left alone by pasted channel settings, and kept by render in place where the file lacks the pan.

- `tests/mixerwindow_tests.cpp`: the panner's knobs and the Surround Pan section on a strip that moves between a stereo
  and a 5.1 output, and the Ambisonics Decoder section on an Ambisonics strip; the panner's miniature on a `.surround`
  strip without speaker buttons, its room's size in a default strip on 7.1.4, a drag in it, a middle-button drag that
  leaves the mixer unscrolled and stops at the floor, and a double click opening the panner's window without moving the
  source, which shows the room, its restriction buttons and the Orbit Center knob, and follows the channel and the
  automation; the drags' movement restrictions, Shift, Jump to Positioning Handle and middle-button height and front
  drags, and the restriction button that lights while its modifier key is held and the chosen one again when it goes
  up; the window's Mute and Solo of its channel and its track's Read and Write, one undo step each, disabled where
  there is no lane to read or no track to write, and a level meter per channel of the format that shows the level the
  channel plays at; a stereo source's sides dragged one at a time in the top view, with the other side staying where
  it was and the center, the Signal Width and the Rotate Signal following, in one undo step; the speaker buttons around the room with no overlaps, within the view, with LFE outside and no buttons in
  Ambisonics; the room's and overview's curve points against the handles and marks, the rear view's floor at the bottom,
  a height below the floor shown on it, and a stereo source's position handle, sides and overview marks; the panner
  window's knobs for the pan, each setting and the Elevation switch, following the engine, with one drag as one undo
  step, Reset by Alt/Opt-click in one undo step and Bypass, its settings disabled from the channel and the
  destination and following the output, Bottom-Top Pan disabled while elevation is off, and the extended display
  hiding Bottom-Top Pan, the scale controls, the tilts and Elevation; the Object Mode panel's speaker
  zones, Speaker Snap and Object Size for an ADM object's source track, its zone squares, the last active zone staying
  on and the panel leaving Object Mode when the object is removed; a send's and a cue send's miniature, there only with
  a surround destination, a drag in it that changes the send alone in one undo step, a miniature removed during a
  middle-button drag, and the window for the send: its name, its own speaker buttons and settings, Reset, no Bypass,
  following the channel and its automation unchanged while linked, and empty once the destination is stereo or the cue
  mix is gone.
- `tests/inspector_tests.cpp`: the panner's miniature in the Surround Pan section, its speaker buttons' solo, mute and
  disable, Ctrl/Cmd-click soloing alone, the active zone squares in Object Mode, and the section unavailable where the
  channel has no surround panner.
- `tests/routing_tests.cpp`: a send's surround panner on a 5.1 destination (C, Ls and L), saved, loaded, undone and
  refused out of range, unknown surround fields refused by the schema, and `sendPannerFor`'s choices; linked sends
  following the channel's room position, front automation and bypass, a channel without the surround panner giving them
  the default surround settings after its output changes and in a new session, also with speaker states saved on the
  channel, the send schemas taking only the panner fields, a send's surround change gliding over 5 ms, a send's speaker
  states gliding there as well as its channel's for a linked one, and a send's own soloed, muted and disabled speakers,
  saved, undone and refused while linked, when it has its channel's.
  `tests/cuemixes_tests.cpp`: a mono cue send into a 5.1 cue mix at Ls then L with its own surround settings, the
  project round-trip, undo and refused values, unknown surround fields refused, pan and surround changes gliding over 5
  ms, and a muted speaker that glides its gain. `tests/linkgroups_tests.cpp`: a send's speaker states going on to a
  linked channel's send, or the whole state with `absolute`.
