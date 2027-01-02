# External hardware

Hardware effects and instruments used like plugins, routed through the audio device's outputs and inputs (#1867,
reference manual pp. 45–53, 563, 998). The rows of two pages of the Audio Connections set up all of a piece of hardware:
its audio ports, its MIDI device and output port, and the MIDI clock and timecode that it gets.

- **Setup** (pp. 46–47). An external effect has a name, a send and a return with one device port per channel (1 for
  mono, 2 for stereo, up to 25), a delay in milliseconds, a send and a return gain in dB, and `midiDevice`, the
  installed MIDI device it is associated with (empty for none). They belong to the computer, not to a project (p. 51):
  the user setting `audio.externalEffects`, by name, which `externalEffect.add`, `externalEffect.set` and
  `externalEffect.remove` change. An association stays when its MIDI device is removed, and settings entries from
  before it load with none. `externalEffect.list` lists them with `used` (a slot of the project has it) and
  `missingPorts` (ports the open device doesn't have, which stay silent). Ports aren't exclusive (p. 53): effects and
  busses may share them, and outputs that share a port add up there.
- **External instruments** (pp. 48–50, 998). An external instrument has a name, a main return with one device input port
  per channel (`returnPorts`: 1 for mono, 2 for stereo, up to 16), up to 15 more mono and stereo ones
  (`furtherReturns`, a list of ports for each), a delay in milliseconds and a return gain in dB for all of them, and
  `midiDevice`, the installed MIDI device whose output port plays the track's MIDI (empty for none). They belong to the
  computer, not to a project (p. 51): the user setting `audio.externalInstruments`, by name, which
  `externalInstrument.add`, `externalInstrument.set` and `externalInstrument.remove` change. `externalInstrument.list` lists them with `used` (the
  instrument of a track of the project is it) and `missingPorts` (return ports the open device doesn't have, which stay
  silent), and `missing` names the ones tracks play but that aren't set up. Favorites (pp. 50-51) keep an instrument's
  settings, by its name, in the user setting `audio.externalInstrumentFavorites`: Add Selected Instrument to Favorites
  (`externalInstrument.saveFavorite`), a click on one to set the instrument up with them, a new one or in place of its
  settings (`externalInstrument.applyFavorite`), and Remove Favorite (`externalInstrument.removeFavorite`). Changing or
  removing an instrument leaves its favorite as it is, and `externalInstrument.list` lists them as `favorites`, with
  their MIDI device. The instrument track plays one with
  `channel.set instrument` `externalInstrument:<name>`: the track's MIDI goes to the MIDI device's output port, and what
  comes in on the return ports becomes the track's audio, converted like an external effect's return. Two tracks that
  play the same external instrument each get the whole return, so it sounds twice. Its latency is the device's round
  trip plus its delay, so delay compensation lines it up with the other tracks, and the gain glides. A project whose
  instrument isn't set up keeps it: the track's instrument is `unavailable` and silent, `plugin.problems` gives the
  reason `externalInstrument`, and setting one up with that name connects it again. The instrument selectors offer the
  ones that are set up after the collection's instruments, tagged External (p. 49): choosing one makes an instrument
  track or a rack instrument play it, and the Add Track and Add Rack Instrument dialogs list them too.
- **Several returns** (p. 48). The main return plays on the instrument's own channel. The further ones are outputs of the
  instrument like those of a plugin with several ([plugin-slots.md](plugin-slots.md)): `instrument.outputs` lists them
  as Return 2, Return 3 and so on, and `instrument.setOutputActive`, or a click on one in the rack's input options,
  gives one a rack return with a channel of its own. Delay compensation, freezes and renders hold them as they do a
  plugin's. Activating one makes the instrument's connection again, so it is silent for a moment.
- **The patch of an external instrument's track** (pp. 998, 1108, 1113). `channel.set` `program` and `bank` choose it, as
  on a MIDI track ([midi-devices.md](midi-devices.md)), on the channel of an instrument track or a rack return that plays
  an external instrument, and only there. It goes to the MIDI device's output port on MIDI channel 1, which an instrument
  track's notes have unless a part's event has another one: when it changes, where playback starts or jumps, when the
  device moves to another port and when the instrument is set up again or activated. Renders through the hardware start
  with it. Another instrument on the channel starts without one, and projects and track presets keep it. The Program
  selectors of the inspector, the track list and the instrument rack offer the patches of the instrument's MIDI device by
  name, as on a MIDI track that plays to the device, with the bank that Bank Assignment gives channel 1. Without an
  installed MIDI device they are disabled, showing Off or the program's number.
- **The parameter window of an external instrument** (pp. 49–50) is its control panel, which Edit opens. It has Activate
  (`instrument.setActive`), Bypass (`instrument.setBypass`), Delay and Return Gain. The latter two are the
  instrument's settings, for every track that plays it, so undo doesn't take them back. The steps of a drag wait for the
  next frame, which sends the newest value. Bypass makes all returns silent within a block, while the MIDI device still
  gets the track's MIDI and delay compensation stays; a deactivated instrument gets no MIDI and adds no latency. The
  bypass is the channel's `instrumentBypass`, saved with the project in GNUbase's entry; another instrument on the
  channel starts without it. A render doesn't need the hardware for a bypassed instrument. For an instrument that isn't
  set up, the panel says so and Delay and Return Gain are disabled.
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
- **A row sets up one piece of hardware.** Beside the audio connections, each effect's and instrument's row has what
  goes to the hardware by MIDI, so that no other dialog is needed: its MIDI Device, Create Device and MIDI Device Manager
  (the commands of the reference's MIDI Device pop-up, p. 38), the MIDI Output that the device is connected to
  (`midiDevice.set` `output`), and MIDI Clock and MIDI Timecode, which make that port one of the destinations of the
  Project Synchronization Setup (`sync.set`, [sync.md](sync.md)) or take it out. They belong to the device and the port:
  rows that share a device or a port show the same, and after a change of the output the boxes show what goes to the new
  port. Without an installed device the output is disabled, and without an output the boxes are. The row follows other
  clients, the sync setup and ports that come and go.
- **Create Device** (pp. 38, 46) opens Create MIDI Device (`resources/ui/create-midi-device.rml`, the Lua function
  `gnubase.ui.createMidiDevice`) with a name, Define New or GM Device, and the output port. It installs the device and
  associates it with the row's effect or instrument (`{effect = name}` or `{instrument = name}`). Add External Effect and
  Add External Instrument have it beside Associate MIDI Device and choose the new device there.
- **Favorites** (pp. 50–51) keep an effect's settings, by its name, in the user setting `audio.externalEffectFavorites`:
  Favorites > Add Selected Effect to Favorites (`externalEffect.saveFavorite`), a click on one to set the effect up with
  them, a new one or in place of its settings (`externalEffect.applyFavorite`), and Remove Favorite
  (`externalEffect.removeFavorite`). Effects of different names on the same ports keep several configurations of one
  device. `externalEffect.list` lists them as `favorites`, with their MIDI device.
- **The External Instruments page** of the Audio Connections (`#connections-external-instruments`, pp. 48–51,
  [routing.md](routing.md)) sets them up: Add External Instrument asks for a name, the number of stereo and of mono
  returns, 8 of each at most, and the MIDI device to associate (p. 48). The first stereo return is the main one, or the
  first mono one without any. Each instrument's row has a Device Port selector per return channel, value fields for
  the delay and the return gain, a MIDI Device selector and Remove. A return takes the device's inputs, as an effect's
  return does. An instrument's row has no Measure Delay and no send, as nothing goes out to measure. A MIDI device that
  isn't installed any more shows as such and disconnecting it clears the association. Backspace and the context menu
  remove the selected instruments. An instrument's name can't be changed, since projects find it by its name. The setup
  isn't part of the project, so undo doesn't take it back. The steps of a drag in a value field wait for the page's next
  refresh, which sends the newest value, and a changed instrument or MIDI device refreshes the page without reading the
  project. The page reads the MIDI devices when it opens and when they change, not at each refresh. An external
  instrument that tracks play but that isn't set up is listed as "(Missing)", and Connect External Instrument in its
  context menu opens Add External Instrument with its name (p. 51). Its Favorites menu (pp. 50–51) works as the External
  Effects page's, with the instruments' own favorites.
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

- **Rendering through the hardware** (p. 51). Exports, render in place and freeze play through the external effects and
  instruments that their files hold, in real time and with the plugins in real-time mode, so the files have what the
  hardware returned, in line with the rest. A render has the hardware to itself: the project's external effects and the
  MIDI of its external instruments are silent meanwhile, while the rest of it plays on, and several renders take turns.
  What else plays to a send's device port, such as an output bus on the same port, goes to the hardware too. A render
  takes as long as its range, its tail and a second for each external effect or instrument on the way after another. For
  what still sounds into its range, an export plays from at most 30 seconds before it, not from the project's start. The device
  must run (the dummy device, which `audio.render` drives, may stand), else the command is refused and names the effect
  or instrument. The job fails if the device stops, changes, reports another latency or a dropout, or if the computer
  falls more than a second behind, rather than leave a gap in the file; cancelling it ends the notes that it plays.
  Each file is checked on its own: an effect on the rendered channel itself may come after the point it renders from
  (any slot for `source`, post-fader slots for `inserts`, `strip` and `panner`) and then isn't needed, but one on
  another channel that plays into it is. An external instrument is the track's source, so any render of it or of what
  it plays into needs it. A render that needs no hardware runs offline as ever, so a track with an external effect after
  the fader freezes without it, and still plays through it. While it plays through the hardware, the project's MIDI clock
  and MIDI timecode destinations get the render's own clock and timecode, and the live engine sends nothing there
  meanwhile, so hardware that follows the clock goes along with the file, not with what the project plays elsewhere
  ([sync.md](sync.md)). A clock that the project played until the render took over gets its Stop first, as a receiver
  takes the render's Song Position Pointer only while it stands. Once the render ended, was cancelled or its device
  stopped, the destinations get Stop and the live engine starts afresh, from where it plays.
- **MIDI tracks that play into an external instrument's MIDI device** themselves (p. 50), past its track, are in every
  render that holds the instrument, as what plays any other instrument is: exports, render in place and freeze play
  them to the device as the instrument's track plays its own notes, and those of the MIDI sends and drum sounds that
  play to its port too. Render in place and freeze go to the end of their notes too, and lock them while they render.
  An export follows the solo state, and solo silences such a MIDI track when only the instrument's track is soloed, as
  it does in playback; render in place and freeze don't follow it. What the MIDI sends of other tracks play to the port
  is silent with their track's solo state, mute button and mute automation, as in playback, an instrument track's too,
  and a send to the port that its track plays to anyway merges with the track's output. A send or a drum sound of a track
  that the instrument's audio reaches, as a side-chain source, say, would close a loop and is left out. Two external
  instruments on one MIDI device get the notes once, and each has its return.
- **The project preview** (p. 133, [project-files.md](project-files.md)) plays in real time through the external effects
  and instruments on the way to the main mix, as an export does: `project.createPreview` then starts a job, which can
  be cancelled and whose progress the window shows, and the project gets the preview when it is done. Close Project
  with Create when Closing Projects waits for it, at most 30 seconds, and only while the device runs; without the
  preview it closes all the same.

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
itself outputs the device's return inputs with its return gain, 0 while it is bypassed, and reports the setup's latency.
It has an audio output port for each return, the main one first, so further returns take the way of a plugin's further
outputs.

`playThroughInstruments` (`src/engine/document/renderinplace.h`) makes a render's copy of the project in which a MIDI
track, MIDI send or drum sound that plays to an external instrument's port plays to the instrument's track instead, whose
events go to the same port. So the routing rules, ranges and locks of render in place hold for it without a case of its
own. An instrument track's MIDI send to another instrument isn't silenced with its track, unlike one to a port, so such
a send has `EffectSlot::followsMute` in the copy. A track whose drum sounds would close a loop gets a drum map of its
own there, in which they are muted, as tracks share maps.

`HardwareRender` (`src/engine/audio/hardwarerender.h`) connects a render's private engine to the live one. The render
runs behind the device by up to a second, its buffer: once the device has brought a block's inputs, the job renders that
block with them, and its sends leave with the device's block a buffer later. So an external effect's or instrument's
latency in the render is the live one plus the buffer, which delay compensation and the files' skipped latency cover,
and Constrain Delay Compensation leaves out. The audio thread copies its inputs into a ring and adds the due sends from
another one, without waiting: what isn't rendered in time fails the render. The private engine's MIDI ports are the
instruments' ports by the same keys (`HardwareRender::midiBackends`), and pass their messages, timed in the render's
frames, to the audio thread, which keeps them and sends each at the live ports when it is due, as they come track by
track, not in time order. It resets those ports before the render's first block and after its last one. The project's synchronization
destinations are its ports as well (`Setup::sync`), which the private engine's `SyncOutput` clocks and timecodes from
its own playback, while the live engine's `handOverToRender` sends Stop to a clock that ran and then drops what it
would send; the audio thread sends Stop to those ports once the render let go of them, and when the device stops
during it (#3334). The job connects
right before the first block, between two blocks of the device, and the audio thread lets go of the render at the block
after it finished; stopping the device does it at once. Before an offline block (`audio.render`), the live engine waits
for the render instead, so tests don't depend on how fast either is.

## Not yet

- Adding a return to an external instrument or removing one in its page: `externalInstrument.set` does it with
  `furtherReturns`.

## Checks

`tests/externaleffects_tests.cpp`, over the dummy device's loopback: the send and the return sample by sample, in line
with another track, with one and with four threads, and bypassed; delay, gains and a new device latency while in use; a
mono effect in a stereo slot and a stereo one in a mono slot; an effect channel that a send feeds; two slots with the
same effect; Measure Delay finding a second round trip, nothing coming back, a second measurement meanwhile and a device
that stops, an export that waits for a measurement, and the measurement refused during one; the MIDI device association
in the settings, favorites and measuring event; the commands, the user setting and a project whose effect isn't set up;
exports sample by sample, also of a later range, while the project plays through the same effect, through two effects
after one another, cancelled, with a dropout, the device closed or a new latency meanwhile and two at once; freezes and
renders in place; those that don't need the effect; a preview cancelled, and those that don't need the effect; exports with a device that stands, and one
with a device that runs by its own clock; and favorites. `tests/inserts_ui_tests.cpp`: the insert effect selector
listing external effects, also as favorites, and inserting one; the control panel's values, a drag, Measure Delay with
its errors, and an effect that isn't set up. `tests/audioconnections_ui_tests.cpp`: the External Effects page, its MIDI
device association and missing device, favorites, connecting a missing effect, Measure Delay opening the device's window
only while the device is installed, and the page not reading the MIDI devices on each refresh; the External Instruments
page, its add dialog with the return configuration and the MIDI device, the return ports, the delay and the return gain
with a drag's one command and no project read, a change from another client, and removing an instrument with Backspace;
and an instrument the project misses with Connect External Instrument, which goes with the last track that plays it.
It also covers an instrument with a stereo and two mono returns, each with its ports, and the instruments' favorites; and
on both pages a MIDI device created from the add dialog and from a row, the row's output port, its MIDI clock and
timecode beside another destination, changes of another client, a port that goes, and the MIDI Device Manager.
`tests/localizeddialogs_ui_tests.cpp` audits the pages and the add dialogs in pseudo mode.
`tests/externalinstruments_tests.cpp`: a stereo and a mono return beside the main one, each on its own channel, sample by
sample and in an export, with the return gain, and the bypass of all, which a project keeps; the track's MIDI arriving
at the MIDI device's output port, the return sample by
sample in line with another track, delay, return gain and a new device latency while in use; the settings, the user
setting on another engine and a project whose instrument isn't set up; an export with the instrument's return and MIDI,
one with two instruments whose notes arrive in time order, a freeze, a cancelled export that ends its note, a preview,
one whose project was closed meanwhile, and the one that Close Project waits for; the notes that MIDI tracks play into
the instrument's device by a port, a device and a MIDI send, each once, in exports of the mix, of the track and of its
complete signal path, in render in place and in a freeze, which go to their end and lock them, and not with the
instrument's track soloed; MIDI sends to the port, compared with playback: to the track's own port, and of an instrument
track, heard, muted by its button and by its automation and with another track soloed, and a send and a drum
sound left out as they would close a loop; the automation of a hosted plugin in every kind of export, render in place
and freeze, with and without such a MIDI track; drum sounds on the port in an export and a freeze, which ends with
them; no track routed to the device while its instrument renders; exports with an independent track loop and a cycle beside such a MIDI track; an
instrument's settings kept as a favorite, recalled over its settings and when it isn't set up, and the favorite in another engine; and an export's MIDI clock and MTC to a destination that the hardware plays through,
across a tempo change, with the project playing elsewhere meanwhile and the live engine's clock off the port, and the
Stop of a cancelled export and of one whose device stops; and a patch sent to the MIDI device when it is chosen, before
the first note of playback and of an export, and on another port, which projects and presets keep and another instrument
clears, and which comes with its instrument from a multi-track preset that keeps only the MIDI tracks' channel.
`tests/addtrack_tests.cpp`: the Instrument list offering the
external instruments that are set up, tagged External, adding a track that plays one, and dropping the one that isn't
set up any more; `tests/mididevices_ui_tests.cpp` and
`tests/instrumentrack_ui_tests.cpp`: the Program selectors of the inspector, the track list and the rack offering the
device's patches, and disabled without a device; `tests/instrumentrack_ui_tests.cpp`: the parameter window with its switches, a typed delay, a dragged
gain, changes of another client and an instrument that isn't set up; and `tests/inspector_tests.cpp` and
`tests/instrumentrack_ui_tests.cpp`: the inspector's, the track list's and the rack's lists offering one, choosing it, and naming
it without the prefix once it isn't set up. The drag
test in `tests/audioconnections_ui_tests.cpp` renames a track while a drag runs in a value field of either hardware
page, which refreshes the dialog in full, and checks that the row and the drag stay.
