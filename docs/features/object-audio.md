# Object-based audio and ADM

Exporting beds and objects as an ADM Broadcast Wave file (#189, reference manual pp. 837–854, 1547). The panner that
places objects is in [surround.md](surround.md), the render behind the export in [mixdown.md](mixdown.md).

- **Beds and objects.** A bed is a mix for fixed speakers, usually a group channel; an object is a mono signal with its
  position in the room as metadata, which a renderer places on whatever speakers there are. In GNUbase any mono or stereo
  channel can be an object: while it plays into an output bus or group in a surround or 3D format, the surround panner is
  its renderer, so the mix is heard on that bus's speakers.
- **`adm.export`** (`src/engine/audio/admexport.cpp`) writes a bed, objects or both as one 24-bit WAV file at the
  project's sample rate, as a cancellable job. It renders with `mixdown.export`'s private render: the bed as it plays, and
  the objects from its render point `fader`, after the fader and the mute and before the panner. A bed is stereo, LRC,
  5.0, 5.1, 7.0, 7.1, 7.0.2 or 7.1.2 (p. 839). Each mono object takes a file channel after the bed's; a stereo channel
  becomes two objects, `<name> L` and `<name> R`, each with its own position. There can be 128 (p. 837). An object whose
  channel plays into the bed is refused, since the file would have it twice, and so is one with a plugin in a post-fader
  slot that is active and not bypassed, since the file would lack it. The file's folder is created if needed.
- **Positions.** The room of the surround panner is ADM's cartesian one, so `pan`, `front` and `height`, with a stereo
  channel's `width` and `rotation`, are the object's X, Y and Z. They follow their automation in blocks of 10 ms, between
  whose ends a renderer interpolates; blocks that stay in place are joined. The job works them out, as that takes a while for many objects. A step in the automation so takes up to 10 ms.
  `panBypass` puts the object in front.
- **Metadata** (`src/engine/audio/admdocument.h`). The `axml` chunk has the Audio Definition Model of ITU-R BS.2076-2: a
  programme with one content, an audio object for the bed (type DirectSpeakers, with BS.2051's speaker labels) and for
  each object (type Objects), with their pack, channel, stream and track formats, all defined in the file. The `chna`
  chunk (BS.2088) ties each file channel to its track, format and pack. Files over 4 GB are RF64, as other exports.
- **Checks.** `tests/adm_tests.cpp`: a bed and mono and stereo objects with their audio, `chna` entries, ids that all
  refer to something, speaker labels and positions; automated positions in blocks that meet; joining blocks; and what is
  refused.

## Not yet

The ADM authoring window with its list of objects, object ids and groups, the setup assistant, and an object structure
saved with the project (pp. 840–844, 848–853); importing ADM files; the renderer's own panel, trims, downmix and binaural
settings and their metadata (pp. 845–851); object size, zones and speaker snap (p. 854); external renderers.
