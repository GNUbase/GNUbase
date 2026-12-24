# External hardware

Hardware effects used like plugins, routed through the audio device's outputs and inputs (#1867, reference manual
pp. 45–53, 563). External instruments and the setup views come later.

- **Setup** (pp. 46–47). An external effect has a name, a send and a return with one device port per channel (1 for
  mono, 2 for stereo, up to 16), a delay in milliseconds, and a send and a return gain in dB. They belong to the
  computer, not to a project (p. 51): the user setting `audio.externalEffects`, by name, which `externalEffect.add`,
  `externalEffect.set` and `externalEffect.remove` change. `externalEffect.list` lists them with `used` (a slot of the
  project has it) and `missingPorts` (ports the open device doesn't have, which stay silent). Ports aren't exclusive
  (p. 53): effects and busses may share them, and outputs that share a port add up there.
- **In a slot** (p. 47). The plugin id `external:<name>` names one, so `plugin.insert` puts it into an insert slot of
  any channel with audio; on an effect channel it is a send effect. The insert effect selector lists the external
  effects under External Plug-ins. The slot's audio goes to the send ports and what arrives at the return ports goes on
  in the channel. A side with as many channels as the slot connects one to one; a mono send takes the average of the
  slot's channels, a mono return goes to all of them. So a mono track with a stereo effect sends its channel to both
  ports and gets the average of both returns. Slots that name the same effect share the hardware: their sends add up,
  and each gets the whole return. The safe mode doesn't refuse external effects, as they load no code.
- **Delay compensation** (pp. 45, 994). A slot reports the device's input and output latency plus the effect's `delay` as
  its latency, so the graph delays the other paths by as much, a bypassed slot too, and `channel.latency` shows it. The
  reference compensates only effects with a MIDI device; GNUbase always does. When the device's latency, the delay or a
  port changes, the slot is made again with the new one; gains glide.
- **Measure Delay** (p. 48). `externalEffect.measureDelay` is a job that sends one click to the effect, listens for a
  second after the device's round trip, and sets `delay` to how much later than that round trip the loudest return came.
  A tenth of a second of silence goes before the click, and all external effects are silent meanwhile. A device that
  reports its latency wrong gets a delay that corrects it, also a negative one. It fails if nothing louder than -54 dBFS
  comes back or the device stops.
- **Missing effects** (p. 51). A project names its external effects. Where one isn't set up, its slot is kept, its status
  is `unavailable` and it passes the audio on; `externalEffect.list` names it in `missing`. Setting up an effect of that
  name connects it again at once.

## In the engine

`ExternalEffect` (`src/engine/audio/externaleffects.h`) is a plugin like the built-in ones, so slots host it with their
bypass, latency and status, and `SlotInstances` makes it from the `ExternalEffectSetup` that the audio engine works out
for the open device; another setup makes a new instance. In each block the audio thread hands it the device's inputs
before the graph runs (`setInputs`). It writes its send into a buffer of its own, and after the graph the audio thread
adds the sends to the device's outputs in the order of the slots (`addSends`), so the sum is the same for any number of
threads. Audio sent in a block leaves with it, and what the device brings in the same block was sent a round trip
earlier, which is the latency it reports.

## Not yet

- Rendering through the hardware (p. 51): exports, render in place and freeze run on an engine of their own without the
  device, and the project preview with the device stopped, so they are refused if a file or the preview would lack an
  external effect that isn't bypassed. The reference creates the preview in real time then (p. 133). Each file is
  checked on its own: an effect on the rendered channel itself may come after the point it renders from (any slot for
  `source`, post-fader slots for `inserts`, `strip` and `panner`), but one on another channel that plays into it counts,
  also when that channel gets a file too. So a track with an external effect after the fader can be frozen, and still
  plays through it. Rendering in real time over the device is left.
- External instruments (pp. 48–50): return busses with a MIDI device, on instrument tracks.
- The Audio Connections pages: until then external effects are set up with the commands, through MCP or Lua. Also the
  effect's control panel with its delay and gains, favorites (pp. 50–51), a MIDI device for an effect, and one view for
  each piece of hardware with its ports and sync.

## Checks

`tests/externaleffects_tests.cpp`, over the dummy device's loopback: the send and the return sample by sample, in line
with another track, with one and with four threads, and bypassed; delay, gains and a new device latency while in use; a
mono effect in a stereo slot and a stereo one in a mono slot; an effect channel that a send feeds; two slots with the
same effect; Measure Delay finding a second round trip, nothing coming back, a second measurement meanwhile and a device
that stops; the commands, the user setting and a project whose effect isn't set up; and the refused exports, previews,
freezes and renders in place, and those that don't need the effect. `tests/inserts_ui_tests.cpp`: the insert effect
selector listing external effects, also as favorites, and inserting one.
