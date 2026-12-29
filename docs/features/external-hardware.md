# External hardware

Hardware effects and instruments used like plugins, routed through the audio device's outputs and inputs (#1867,
reference manual pp. 45–53, 563, 998). One view for each piece of hardware comes later.

- **Setup** (pp. 46–47). An external effect has a name, a send and a return with one device port per channel (1 for
  mono, 2 for stereo, up to 25), a delay in milliseconds, a send and a return gain in dB, and `midiDevice`, the
  installed MIDI device it is associated with (empty for none). They belong to the computer, not to a project (p. 51):
  the user setting `audio.externalEffects`, by name, which `externalEffect.add`, `externalEffect.set` and
  `externalEffect.remove` change. An association stays when its MIDI device is removed, and settings entries from before
  it load with none. `externalEffect.list` lists them with `used` (a slot of the project has it) and `missingPorts`
  (ports the open device doesn't have, which stay silent). Ports aren't exclusive (p. 53): effects and busses may share
  them, and outputs that share a port add up there.
- **External instruments** (pp. 48–50, 998). An external instrument has a name, a return with one device input port per
  channel (1 for mono, 2 for stereo, up to 16), a delay in milliseconds, a return gain in dB, and `midiDevice`, the
  installed MIDI device whose output port plays the track's MIDI (empty for none). They belong to the computer, not to a
  project (p. 51): the user setting `audio.externalInstruments`, by name, which `externalInstrument.add`,
  `externalInstrument.set` and `externalInstrument.remove` change. `externalInstrument.list` lists them with `used` (the
  instrument of a track of the project is it) and `missingPorts` (return ports the open device doesn't have, which stay
  silent), and `missing` names the ones tracks play but that aren't set up. The instrument track plays one with
  `channel.set instrument` `externalInstrument:<name>`: the track's MIDI goes to the MIDI device's output port, and what
  comes in on the return ports becomes the track's audio, converted like an external effect's return. Two tracks that
  play the same external instrument each get the whole return, so it sounds twice. Its latency is the device's round
  trip plus its delay, so delay compensation lines it up with the other tracks, and the gain glides. A project whose
  instrument isn't set up keeps it: the track's instrument is `unavailable` and silent, `plugin.problems` gives the
  reason `externalInstrument`, and setting one up with that name connects it again.
- **The External Effects page** of the Audio Connections (`#connections-external`, pp. 46–51, [routing.md](routing.md))
  sets them up: Add External Effect asks for a name, the send and return configurations and the MIDI device to associate
  (pp. 46, 48), and each effect's row has a Device Port selector per send and return channel, value fields for the delay
  and the gains, a MIDI Device selector, Measure Delay (the reference's Check User Delay), whose failure the message
  line tells, and Remove. A MIDI device that isn't installed any more shows as such and disconnecting it clears the
  association. Backspace and the context menu remove the selected effects. An effect's name can't be changed, since
  projects find it by its name. The setup isn't part of the project, so undo doesn't take it back. The steps of a drag
  in a value field wait for the page's next refresh, which sends the newest value, and a changed effect or MIDI device
  refreshes the page without reading the project. The page reads the MIDI devices when it opens and when they change,
  not at each refresh.
- **Favorites** (pp. 50–51) keep an effect's settings, by its name, in the user setting `audio.externalEffectFavorites`:
  Favorites > Add Selected Effect to Favorites (`externalEffect.saveFavorite`), a click on one to set the effect up with
  them, a new one or in place of its settings (`externalEffect.applyFavorite`), and Remove Favorite
  (`externalEffect.removeFavorite`). Effects of different names on the same ports keep several configurations of one
  device. `externalEffect.list` lists them as `favorites`, with their MIDI device.
- **In a slot** (p. 47). The plugin id `external:<name>` names one, so `plugin.insert` puts it into an insert slot of
  any channel with audio; on an effect channel it is a send effect. The insert effect selector lists the external
  effects under External Plug-ins. The slot's audio goes to the send ports and what arrives at the return ports goes on
  in the channel. A side with as many channels as the slot connects one to one; a mono send takes the average of the
  slot's channels, a mono return goes to all of them. So a mono track with a stereo effect sends its channel to both
  ports and gets the average of both returns. Slots that name the same effect share the hardware: their sends add up,
  and each gets the whole return. The slot's control panel, which opens when one is inserted (p. 48), has Measure Delay,
  Delay, Send Gain and Return Gain instead of presets and A/B settings: they are the effect's, for every slot that uses
  it, and apply while playing. The slot's own switches bypass and activate it, and its edit button opens the panel, as
  there is no other editor. While a drag changes a value, the newest one waits for the command before, as each writes
  the settings file, and the field shows it meanwhile. The safe mode doesn't refuse external effects, as they load no
  code.
- **Delay compensation** (pp. 45, 994). A slot reports the device's input and output latency plus the effect's `delay`
  as its latency, so the graph delays the other paths by as much, a bypassed slot too, and `channel.latency` shows it.
  The reference compensates only effects with a MIDI device; GNUbase always does. When the device's latency, the delay
  or a port changes, the slot is made again with the new one; gains glide.
- **Measure Delay** (p. 48). `externalEffect.measureDelay` is a job that sends one click to the effect, listens for a
  second after the device's round trip, and sets `delay` to how much later than that round trip the loudest return came.
  A tenth of a second of silence goes before the click, and all external effects are silent meanwhile. A device that
  reports its latency wrong gets a delay that corrects it, also a negative one. It fails if nothing louder than -54 dBFS
  comes back or the device stops. When the measurement starts, the command emits `externalEffect.measuring` with the
  effect's name and its `midiDevice`; the app opens that MIDI device's panel window (p. 48), from the page and from the
  effect's control panel, unless the device isn't installed.
- **Missing effects** (p. 51). A project names its external effects. Where one isn't set up, its slot is kept, its
  status is `unavailable` and it passes the audio on; `externalEffect.list` names it in `missing`, and its control panel
  says so. The External Effects page lists it as "(Missing)", and Connect External Effect in its context menu opens Add
  External Effect with its name. Setting up an effect of that name connects it again at once.

## In the engine

`ExternalEffect` (`src/engine/audio/externaleffects.h`) is a plugin like the built-in ones, so slots host it with their
bypass, latency and status, and `SlotInstances` makes it from the `ExternalEffectSetup` that the audio engine works out
for the open device; another setup makes a new instance. In each block the audio thread hands it the device's inputs
before the graph runs (`setInputs`). It writes its send into a buffer of its own, and after the graph the audio thread
adds the sends to the device's outputs in the order of the slots (`addSends`), so the sum is the same for any number of
threads. Audio sent in a block leaves with it, and what the device brings in the same block was sent a round trip
earlier, which is the latency it reports.

`ExternalInstrument` (`src/engine/audio/externalinstruments.h`) is the same for an instrument track: its
`InstrumentChannel` writes the events its instrument gets to the node's output events when the instrument is an external
instrument, and the audio engine attaches that node to the MIDI output port of the instrument's MIDI device
(`midiOutputPort`), so the port gets the notes, controllers and program changes at their frames' times. The plugin
itself outputs the device's return inputs with its return gain, and reports the setup's latency.

## Not yet

- Rendering through the hardware (p. 51): exports, render in place and freeze run on an engine of their own without the
  device, and the project preview with the device stopped, so they are refused if a file or the preview would lack an
  external effect that isn't bypassed or an active external instrument. The reference creates the preview in real time
  then (p. 133). Each file is checked on its own: an effect on the rendered channel itself may come after the point it
  renders from (any slot for `source`, post-fader slots for `inserts`, `strip` and `panner`), but one on another channel
  that plays into it counts, also when that channel gets a file too. An external instrument is the track's source, so
  any render of it or of what it plays into is refused. So a track with an external effect after the fader can be
  frozen, and still plays through it. Rendering in real time over the device is left.
- The External Instruments page of the Audio Connections, its favorites, and choosing an external instrument in the
  instrument selectors; MIDI device patches for an external instrument track.
- Several mono and stereo returns per external instrument (p. 48): here it is one return of up to 16 channels.
- Bypass External Instrument (p. 50): an external instrument is the track's instrument and has no bypass switch of its
  own.
- One view for each piece of hardware with its ports and sync.
- The MIDI Device pop-up's Create Device and MIDI Device Manager commands (p. 38), and creating a device from Add
  External Effect (p. 46).

## Checks

`tests/externaleffects_tests.cpp`, over the dummy device's loopback: the send and the return sample by sample, in line
with another track, with one and with four threads, and bypassed; delay, gains and a new device latency while in use; a
mono effect in a stereo slot and a stereo one in a mono slot; an effect channel that a send feeds; two slots with the
same effect; Measure Delay finding a second round trip, nothing coming back, a second measurement meanwhile and a device
that stops; the MIDI device association in the settings, favorites and measuring event; the commands, the user setting
and a project whose effect isn't set up; and the refused exports, previews, freezes and renders in place, those that
don't need the effect, and favorites. `tests/inserts_ui_tests.cpp`: the insert effect selector listing external effects,
also as favorites, and inserting one; the control panel's values, a drag, Measure Delay with its errors, and an effect
that isn't set up. `tests/audioconnections_ui_tests.cpp`: the External Effects page, its MIDI device association and
missing device, favorites, connecting a missing effect, Measure Delay opening the device's window only while the device
is installed, and the page not reading the MIDI devices on each refresh. `tests/localizeddialogs_ui_tests.cpp` audits
the page and the add dialog in pseudo mode. `tests/externalinstruments_tests.cpp`: the track's MIDI arriving at the MIDI
device's output port, the return sample by sample in line with another track, delay, return gain and a new device
latency while in use; the settings, the user setting on another engine and a project whose instrument isn't set up; and
the refused exports, previews, freezes and renders in place.
