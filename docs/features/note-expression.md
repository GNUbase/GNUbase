# Note expression

Per-note expression (#176, reference manual pp. 1293-1318): a note carries its expression, such as its tuning,
pressure and brightness over time, as one unit with it. MPE input records into it, and playback sends it to the
instrument with the note.

## In the engine

**Expression points.** A note's `expressions` are points `{type, position, value}`, sorted by position: `position` is in
ticks from the note's start, so the points move, quantize, copy and delete with the note. `type` is one of the plugin
API's common expressions (`plugin::NoteExpression`, [plugin-api.md](../plugin-api.md)) or a MIDI message (#2207,
reference manual p. 1294), each in its unit:

| Type | Value |
|---|---|
| `volume` | A linear gain, 0-4 |
| `pan` | 0 left, 0.5 center, 1 right |
| `tuning` | Semitones, -120 to 120 |
| `vibrato`, `expression`, `brightness`, `pressure` | 0-1 |
| `cc0` to `cc127`, `aftertouch`, `polyPressure` | 0-1 |
| `pitchBend` | 0-1, 0.5 centered |

MIDI expression points play as ordinary MIDI messages on the note's played channel while it sounds, after its note-on at
the same sample; poly pressure uses its played pitch too, including transposition. The points follow a drum note's sound
output too, even when another sound shares its played key and channel. Like the common expressions, points at or after
the note's end stay saved but do not play, except in its release phase (below), and a track's expression bypass silences
them. They use the engine's full controller resolution and the usual MIDI 1.0 min-center-max scaling at MIDI
destinations. They do not send the common expressions' MPE initial values or reset controllers when a note starts or
ends: channel-wide messages affect all notes sounding on that channel, as MIDI does. The common expressions keep their
plugin and MPE playback. The engine converts MIDI expression kinds before sending to plugins, so a plugin receives MIDI
messages rather than plugin note expression events for them.

`note.add` and `note.set` take them (`note.set` replaces a note's points), `project.get` lists them with each note
that has any, and they are saved in the project's GNUbase entry. `note.replaceExpression` replaces only the points of
one expression in a span of each note it names, from `from` to `to` (ticks from the note's start, both included), with
the points it gives there, and keeps the note's other points as the project has them (#1795): an edit that a client
makes before it has seen its last one keeps that one. Its points end up sorted by position, a new one after the old
ones at its position; it is one undo step, and changes that leave every note's points as they were change nothing,
so the project doesn't count as modified (run on its own: in a `history.transaction` the transaction counts as a
change). The commands refuse a point more than the longest project's end after its note's start (#1831), so that the two
can't overflow together (#1906); past the note's end is fine, as a note shortened by the trim tool keeps its points
there. A project whose file has points out of range loads with them clamped, as the notes' other values, their positions
cut at the longest project's end, and without points of expressions it doesn't know.

**A plugin's own expressions** (#1516). `plugin.noteExpressions` reports the note expressions a slot's plugin lists for
a note input port and MIDI channel (port 0 and channel 0 by default), with their ids, names, short names, units,
ranges, defaults, steps and flags (`plugin::NoteExpressions`, [plugin-api.md](../plugin-api.md)); entries with a broken
id, range or default are left out, as the proxy leaves them out. A note's point may carry a plugin's own expression as
its `type`, `plugin<id>` from `plugin::g_firstPluginExpression` (65536) on, such as `plugin65536`: `note.add`,
`note.set`, `note.replaceExpression`, `project.get` and the project file take it, with its value in the plugin's unit,
which only the plugin knows, so the engine doesn't clamp it. Playback sends it to the plugin as a note expression with
that id, and a jump into a note chases it like the common expressions; the engine's MIDI output and MPE have no message
for it. A note split, resized at its start or glued keeps it like the common expressions; at a glue join where the
other note has no point of it, it gets no default, as vibrato and expression, because the plugin decides. GNUbase's
entry of a DAWproject file keeps it; `project.xml` has no type for it and leaves it out. The key editor's expression
lanes take it: its Parameter Selection lists the own expressions of the view's instruments with the plugin's names,
and its overlay and expression editor use the plugin's range. `plugin.parameters` carries an instrument's own
expressions to the document: the engine reads them when it reads the instrument's note names and announces them when
they changed, so `audio.updatePlugins` never asks a plugin for them. The editor view lists them in `noteExpressions`.

**Trimming and removing** (#1516, p. 1314). `noteExpression.trim` removes each named note's expression points at or
after its end, and after its release phase ends, where they never play; `noteExpression.remove` removes all expression
points of the notes it names. Both work on a part's notes, or those named in `notes`, and return the parts they changed.
The MIDI menu's Note Expression submenu offers both as Trim Note Expression to Note Length and Remove Note Expression
(`midi.trimNoteExpression`, `midi.removeNoteExpression`), on the edited notes or the selected notes or parts.

**In DAWproject files** (#1516). GNUbase's entry (`gnubase.json`) has every note's `expressions` as they are, and
GNUbase's own files load from it. `project.xml` has them too, inside the `Note` elements, for other applications and
for a file that another one changed, which loads from `project.xml` alone as for every other data
([project-files.md](project-files.md)), so nothing outdated comes back from GNUbase's entry. A note's expression is one
`Points` timeline, or `Lanes` with one for each type, with times in beats from the note's start
(`engine/dawproject/noteexpressions.cpp`):

| Expression | DAWproject type | Unit written | Units read besides |
|---|---|---|---|
| `volume` | `gain` | `linear` | `normalized`, `percent`, `decibel` |
| `pan` | `pan` | `normalized`, 0.5 the center | `linear` from -1 to 1, `percent` |
| `tuning` | `transpose` | `semitones` | `linear`, as semitones |
| `brightness`, `pressure` | `timbre`, `pressure` | `normalized` | `linear`, `percent` |
| `pitchBend`, `aftertouch`, `polyPressure`, `cc0` to `cc127` | `pitchBend`, `channelPressure`, `polyPressure`, `channelController`, on the note's channel and key | `normalized` | `linear`, `percent` |

DAWproject has no type for `vibrato` and `expression`, nor for the release phase's length: only GNUbase's entry has
them. Points that never play, after the note's end and its release phase, aren't written; those in the release phase
are. Every point is written as `hold`, as playback plays it. On reading:

- Points after the note's end are kept, but don't play, as the format doesn't say what they mean and the note gets no
  release phase from them.
- A `linear` segment becomes steps of 1/64 of a beat up to the note's end, or 1024 longer ones. It is linear in the
  timeline's unit, so a ramp in decibels is one, and only its steps are clamped; from or to `-inf` decibels it is
  linear in gain. It is linear in beats also where times are in seconds: a tempo change inside it puts its steps
  slightly off. An `interpolation` left out is `hold`, as the format has it.
- The segments of a file add at most 1048576 points, those of hidden notes as many again. The steps after that are left
  out, which is one of the load's `warnings`.
- Points are in the time unit of the nearest timeline inside the note that has one, else in the clip's; seconds follow
  the tempo from the note's start on, and so does the length of a note in a clip in seconds.
- What holds or a ramp has reached at the note's start becomes its initial point; earlier points are left out. Of
  several points at one time the last one counts, and of several timelines of one expression the last one with points,
  both in the document's order.
- Values out of range are clamped. Left out are notes without a finite time, points without a finite time and value
  (`-inf` decibels are silence), types and units that the table doesn't have, a controller without a number from 0 to
  127, and MIDI messages for another channel or key than the note's. Without a `unit`, values are in the one GNUbase
  writes.

**Release phase** (#1515, p. 1313). A note's `releaseLength` (`note.add`, `note.set`, in ticks, 0 by default) is how
long after its end its points still play, while the instrument lets it fade: up to the part's end, and until another
note starts on its key. The instrument gets them after the note-off, as it gets what an MPE device sends for a released
note. Cutting a note leaves the release phase with the rest, gluing keeps that of the note that ends last, and
stretching stretches it. A jump of playback into a release phase, and a cycle lap whose play probability left the note
out, play nothing of it. Not played yet: the release phases of drum sounds that go to an output of their own. Merge MIDI
in Loop drops the release phase of the notes that go through MIDI effects and keeps that of the others.

**Cutting and resizing.** Splitting a part with `splitNotes` (`event.split`) leaves the first piece of a cut note its
points before the cut, and the rest gets the points from the cut on, moved back by the cut, with each expression's
value at the cut as its initial point. A note whose start `note.set` moves while its end stays (its start resized) keeps
its expression where it is the same way: moved later, the values at the new start become its initial points; moved
earlier, its initial values start at the new start and its other points stay where they were. The key editor's split
tool cuts notes the same way through `note.split` (#1419); a position that cuts none of them changes nothing, and the
project doesn't count as modified. Its glue tool joins a note to the next one of its pitch through `note.glue`: the
glued note keeps its own points up to where the next one started, then has the next one's up to where it ended, and
after a next one that ends inside it its own again, with its values there, so that it plays what the two played (the
points a note has at or past its end, e.g. after the trim tool shortened it, never played). Where one note's points
give way to the other's, an expression that the first one has and the other one has no point of at its start (within
its first sample, as playback takes a note's initial points) gets its default there, as the other note started with it:
MPE's initial values for tuning, pressure and brightness, as playback gives them (one definition,
`defaultExpression`, serves both), unity gain for volume and the center for pan. Vibrato and expression have no default
(the plugin decides), so they keep their value. A point there whose value already plays is left out, so that the
expression editor shows no point that changes nothing: glued again after a split, the note has the expression it had
before, without a point at the cut (within the rest's first sample) that only repeated the value before it (a point
elsewhere that repeats the value before it stays one). The reference manual's glue keeps the first note's properties
(p. 1215), and expression is no property but what the note plays over time.

**Merge MIDI in Loop.** With Include Inserts or Include Sends, MIDI expression points enter the effects as ordinary MIDI
messages through the same conversion as playback. Their in-range results are saved as controller events in the merged
part, with poly pressure on the key the effects play; common expressions stay on the notes. Post sends receive the
inserts' MIDI results, and pre sends receive the original points. As in playback, sends to the track's own instrument
receive poly pressure and common expression with their notes, while channel-wide messages reach that instrument once.
`tests/midieffects_tests.cpp` compares the original and merged messages' sample times and bytes for an insert, a send, a
post send after an insert and a pre send before one, including controllers 0, 74 and 127, pitch bend, aftertouch,
transposed poly pressure and a point at the note's end that must not play. A controller-only part also checks that
filtering channel-wide messages out of an own-output send leaves them playing once without notes.

**MPE input** (pp. 1295-1298, #1514). Each MIDI input port has its own MPE setup, `mpe` in `midi.setPort` and
`midi.ports`, kept in its entry of the user setting `midi.portSettings`, which the studio setup's Note Expression Input
page edits ([studio-setup.md](studio-setup.md)). Its multi-channel input mode (`mode`) is off (the default), MPE's lower
zone (master channel 1, the notes on channels 2 and up), its upper zone (master channel 16, the notes on 15 and down),
channel rotation (the notes on the used channels from `firstChannel` on, without a master channel) or both zones at once
(`both`, #1675), e.g. for a keyboard split into two zones that play two instruments; `channels` is how many channels the
notes have, 15 by default, and rotation's end at 16; `midi.setPort` makes it at most 15 in a zone, which has no more
member channels, so a zone set up with 16 lists and keeps 15. With both zones `channels` is the lower zone's and
`upperChannels` the upper zone's (7 by default, at most 13), together at most 14, as MPE has them: the upper zone keeps
its channels and the lower zone gets at most the rest, so a lower zone of 15 switched to both lists and keeps 7. Both
zones go past the reference manual, whose MPE mode has one zone with channel 1 as its base (p. 1298), for devices that
need them. On the notes' channels, the messages of the three dimensions of the device's input movements, Horizontal/X,
Pressure and Vertical/Y, are the expression of the notes that sound on the channel (#1674, pp. 1296-1298). Each
dimension's MIDI Message (`xMessage`, `pressureMessage`, `yMessage`) is `pitchBend`, `aftertouch` (channel pressure) or
a controller, `cc0` to `cc127`: by default pitch bend, aftertouch and CC 74. Its Note Expression Assignment
(`xExpression`, `pressureExpression`, `yExpression`) is the note expression it plays, one of the seven, MIDI
PolyPressure (`polyPressure`, p. 1299, #1829), which plays the message's value as the poly pressure of the channel's
notes, which then follows each note on the track as poly pressure does, or `none`, which passes the message as it is: by
default none for X, pressure and brightness. Tuning is by the port's pitch range (`pitchRange`, 48 semitones by default,
MPE's), from any message, a controller's center being no bend; volume goes from 0 to its gain of 4, the others from 0 to
1. Use for Tuning (`tuning`, on by default) sets X's assignment to tuning (p. 1297): X plays tuning over its own
assignment (`xExpression`), which it keeps and plays again with Use for Tuning off (for devices that don't glide but
play a new note for each key), `none` by default, so pitch bend stays pitch bend. X's own assignment is never tuning: as
on the page, `midi.setPort` with `xExpression` `tuning` turns Use for Tuning on and keeps X's own (with `tuning` false
it is rejected), and an earlier GNUbase's `tuning` in `midi.portSettings` reads as `none` (#1749). Two dimensions of one
message both play it. The master channel's messages and the notes' channels' other messages are what they were.

**Detected devices** (p. 1295). A MIDI input whose name is a known MPE device's (`midi::detectMpeDevice`: a Seaboard,
LinnStrument, Sensel Morph or Osmose) is listed with the device's name (`mpeDevice` in `midi.ports`) and gets a page of
its own in the studio setup. Until `midi.setPort` changes it, its MPE setup is the device's preset, its factory
settings: MPE's lower zone with its pitch range of 48 semitones. What a call leaves out stays as the preset has it, and
the port's entry in `midi.portSettings` keeps what differs from the preset, so it can be off as well.

**MIDI activity** (p. 1298). While `midi.activityListen` is on, which the studio setup dialog turns on while it is open
(#1749), the audio thread queues what the open inputs receive (up to 256 messages, without system real-time messages
such as clock and active sensing, 0xF8 to 0xFF) for `midi.activity`, which the engine runs itself at most ten times a
second while input arrives and a device processes blocks (the audio engine's cue thread notices it); it takes the
messages with their ports and announces them as the event `midi.activity`, which the Note Expression Input page
shows. A listener that gives `post` has each run post the notes the tracks got from all MIDI inputs and the chord pads,
how many didn't fit after them and whether a device start dropped some before them, to that command, as the key editors
do for step and MIDI input (`editor.played`, [key-editor.md](key-editor.md)). Its runs stay
out of the command log. Each `listener` (the dialog's is `studioSetup`, calls without one share one) turns
it on and off for itself, and it is on while any has it on, so the dialog closing leaves a script's or an MCP session's
on, and their off leaves the dialog's (#1832). Turning `midi.activityListen` on while no listener has it on, and
starting a device, drop what was queued before, so nothing old is announced as new; a second listener turning it on
keeps the queue, which the first one still reads. The cue thread counts the input from before the device started, so
input that arrives before it first runs is announced too (#1886); a test holds it back at its start until `midi.monitor`
has the input (#1889). Rendered offline (`audio.render`), nothing runs it: a client calls it. The user settings
`midi.mpeInput` and `midi.mpePitchRange`, which before #1514 made MIDI recording take every input as MPE's lower zone,
are gone without a migration: a port's MPE input is set up again on the Note Expression Input page.

`midi::MpeInput` does this on the audio thread, per port, before the ports' input merges into all MIDI inputs
(`MidiPorts::take`): it keeps each channel's sounding notes and latest values, without allocating, and the port's setup
reaches it as 64 bits (`midi::MpeSetup::pack`); a changed setup starts its state afresh. Expression messages become note
expression events (`graph::ProcessEvent::Type::NoteExpression`) of the channel's sounding notes; without a note they
only set the channel's state. A released note, or one the sustain pedal holds, still sounds while it fades, so the
channel's messages still apply to it, as MPE has them, until the channel's next note-on: the device gives the channel to
a new note once the old one has faded as far as it is concerned. What comes on a note's channel before its note-on is
its initial state: after the note-on follow its initial values, each the channel's latest one. With Send Initial Value
(`initialX` for the pitch bend, `initialY` for CC 74) a note starts at a fixed value instead, for devices whose input is
relative: the center (no bend, or CC 74 at 64), or for Y the minimum or maximum, whatever the channel's previous note
left, each as the dimension's message would carry it. The fixed value is the channel's from then on, so the channel's
other sounding notes get it too.

So live MPE input reaches the instrument as per-note expression, as playback sends it (below): MIDI thru passes the
events to the tracks that monitor or are record-enabled, and the instrument plays them as note expression, a VST3 plugin
as VST3 note expressions; the VST3 adapter keeps a released note's id for its expression until its key plays again.
The input transformer's modules and the transformer insert (`processors::LogicalStage`) send a note's expression where
its note-on went: transposed, on another channel, to both notes where they insert one, and nowhere where they filter
the note out; the expression of a key whose note-on came before the rules plays as it came. On the track a note's
expression follows the note its key plays, as poly pressure does (`MidiSequencer::modifyInput`): to the track's MIDI
channel and the pitch the MIDI modifiers, Live Input, a drum map or a sound slot make of it, also while the note fades
after its note-off, until the next note-on on its channel, or until another key's note-on starts its note again (a
track with a MIDI channel, Live Input or a drum map that puts keys of several channels on one note): its release has
ended then, so its expression doesn't change the new note (#1685). The input transformer forgets such a released note
the same way. Where the note doesn't play (a muted drum sound, a velocity
or pitch the MIDI modifiers filter out), and for a key whose note-on didn't reach the track (a sound slot's remote
trigger key, or a key held before the track monitored or was record-enabled), its expression and poly pressure go
nowhere. Recording, retrospective recording and the catch range record what the tracks get: each note expression
event is a point of its note where it came (`MidiTakeBuilder`), its initial values at the note's start; what comes
after the note-off isn't recorded, as playback sends only the points within a note. Notes keep their channels. The MIDI
record filter filters note expression by its channel only, as it is no MIDI message. The on-screen keyboard is no port
and plays plain MIDI; `midi.inject` does too, unless its `mpe` gives it an MPE setup to play through, as a port with it
would, so MCP and Lua reach MPE input without a MIDI port. The track keeps that setup's state of the channels from one
call to the next, and a message waits for the next block unless the track's input has room for all it adds, a point
for each note of its channel (`MpeInput::maxEvents`, #1685). `direct` and `mpe` together are refused: `direct`
skips the track's input, where the setup plays (#1819).

**Playback.** The sequencer sends a note's points that lie within it as note expression events
(`graph::ProcessEvent::Type::NoteExpression`, with the note's pitch and channel) where they are, after the note-on at
the same sample. Plugin slots pass them on as the plugin API's `NoteExpression` events, which the VST3 adapter plays
as VST3 note expressions. As MIDI 1.0, what `midi.capture` shows, they are MPE on the note's channel: tuning as pitch
bend with MPE's pitch range of 48 semitones, pressure as channel pressure and brightness as CC 74; the other types have
no MIDI 1.0 message. As MPE senders do, a note's initial pitch bend, pressure and CC 74, its points at its start, come
before its note-on, and of the three that the notes of its channel express, a note starts at MPE's initial value of
each it has no point of at its start (a centered bend, no pressure, CC 74 at 64), so that it doesn't start at what
the channel's previous note left; plugins get these initial values too. What the channel's notes don't express it
doesn't get: a channel whose notes bend and brighten but never press sends no channel pressure. The sequencer's
snapshot marks which of the three each note has a point of at its start, so this costs no lookup per point. So a
recording of an MPE controller plays back to an MPE instrument as it was played. MIDI sends before the modifiers get
the notes' expression too.

**MPE output** (#1516). A MIDI output port can have an MPE zone, `mpeOutput` in `midi.setPort` and `midi.ports`, kept in
its entry of the user setting `midi.portSettings`, which the studio setup's MIDI Port Setup page edits
([studio-setup.md](studio-setup.md)): `mode` is off (the default: every event plays on its own MIDI
channel, the expression as above but after the note-on), `lower` (MPE's lower zone: manager channel 1, the notes on
channels 2 and up), `upper` (manager channel 16, the notes on 15 and down) or `both` zones at once; `channels` is how
many member channels the zone has, 15 by default, and `pitchRange` the semitones of their pitch bend, 1 to 96, 48 by
default. With one zone the MIDI channels of the tracks don't matter: everything that plays to the port, from any track,
send, drum sound or the MIDI click, plays in the zone (`midi::MpeOutput`, `src/engine/midi/mpeoutput.h`), by the MPE
specification (M1-100-UM, version 1.1):

- **A channel for each note.** Each sounding note gets a member channel to itself. Its tuning (scaled by the pitch range
  and ending at it), pressure and brightness are pitch bend, channel pressure and CC 74 there. All three always come
  right before the note-on too, its own at its start or else no bend, no pressure and CC 74 at 64, so it takes nothing
  from the channel's last note. Its poly pressure is channel pressure, as the specification allows none on member
  channels. The other expressions have no message.
- **Which channel** (its appendix A.3): the one with the fewest sounding notes; of the free ones the one that played the
  key last, so that repeated notes don't stack, else the one whose last note-off is the longest ago. A note that starts
  again without a note-off ends first, so it stays on its channel.
- **More notes than channels.** A new note shares a channel then (2.2.4.1), if possible one that doesn't hold its key,
  else that key's note ends first. What a channel gets moves all its notes, and the specification leaves it to the
  device how. Here the last note that started has the channel's expression, and when it ends, the one before it gets it
  back, with its latest values.
- **Note-off.** A note's expression ends with its note-off: MPE receivers ignore it from then on (2.2.6 to 2.2.8). So a
  note's release phase (above) isn't sent, and its bend isn't taken back while it fades: the next note on the channel
  sets its own.
- **Everything else**, pitch bend, controllers, channel pressure and program changes of the tracks, also a note's MIDI
  expression points, goes to the manager channel, whatever channel it was on. So a pedal on one track acts on all that
  play to the port. What a jump or a stop puts back to rest ([playback.md](playback.md)) is found on the manager channel
  too: a control stays where any track sets it there or holds it live.
- **Configuration.** A port that something has been routed to gets the MPE Configuration Message (RPN 6) and the pitch
  range as RPN 0 on every member channel, also for 48, which the message alone sets on devices that follow it fully.
  They come when the setup changes, when the port opens again and after a MIDI reset (`midi.reset`,
  `midi.resetOnStop`), also while nothing plays to the port any more. Before that the notes that sound there end and
  the channels that had notes go back to no bend, no pressure and CC 74 at 64. Off, or the other zone, turns the old
  zone off with a configuration message of no channels. When a zone starts, ends, becomes the other one or gives
  channels to the other one, the pedals, modulation and pitch bend that the tracks left on their old channels go back to
  rest first.
- **Both zones**, e.g. for a device that plays two sounds. `channels` is the lower zone's number of member
  channels and `upperChannels` the upper zone's (7 by default, at most 13), together at most 14: the upper zone keeps
  its channels and the lower one gets at most the rest, as with MPE input (below). A MIDI channel plays in the zone that
  it belongs to at the device: 16 and the upper zone's member channels in the upper zone, all others in the lower one,
  also those that belong to neither. So a track set to channel 16 plays in the upper zone and one set to 1 in the lower
  one, and what an MPE input with both zones of the same size played or recorded comes, as long as the track keeps its
  MIDI channels, out in the zone it came in. Each zone has its manager channel, chooses among its own member channels
  and shares only those; the pitch range is the port's, for both. The lower zone is configured first, then the upper
  one, each with its number: a device takes channels from one zone when the other's message claims them, and the second
  message puts that right. A zone that is no more is turned off before the other one takes its channels.
- **Jumps, cycles and stops** end the notes with playback's own note-offs, a track that leaves the port ends its own, and
  closing the port ends all.

The audio thread allocates the channels after the graph, from all that plays to the port in the order of time, so the
result doesn't depend on the number of processing threads. It allocates no memory: 256 notes can sound at a port with
MPE output, in both zones together, and one more ends the oldest. A note-off that finds no room in the output queue
comes in the next block, also when its track has left the port. A note that doesn't find room for its three values and its note-on doesn't play. Other messages
without room are lost, as on ports without a zone. A MIDI 2.0 port gets the same messages as MIDI 2.0 packets, the setup
as Registered Controllers, as its receivers should ignore the control changes of RPNs (M2-104-UM, 7.4.6 and 7.4.7); the
control changes 101 and 100 before and after them go out too. Off suits such a port better, as MIDI 2.0 has per-note
messages. With ALSA on Linux, messages that are due at the same time may arrive in another order, as each is scheduled
by its own distance from now (`src/platform/midi/alsaseq.cpp`): a note's bend after its note-on, or an RPN's parts
swapped. `drumMap.audition` and a MIDI device's panel send straight to the port, past the zone. `midi.capture` shows
what instruments play and knows no zones.

`tests/mpeoutput_tests.cpp` covers the messages of a zone, its channels, sharing, configuration and a full queue on their
own, and through an engine two tracks on one port, also with controls that only one of them holds, jumps, cycles and
stops, changes while notes sound, a port that its tracks left, a MIDI 2.0 port, `midi.setPort` and the setting; for both
zones their channels, sharing and configuration, and the controls of a track in each. `tests/studiosetup_tests.cpp` and
`tests/settingswindow_ui_tests.cpp` set up the zones on the studio setup's page.

**Jumping into a note** (#1516). Where playback starts, is located or cycles into a note, the note is chased
(`midi.chaseNotes`, [playback.md](playback.md)) with its expression: right after its note-on, at the same sample, as
the plugin formats need it, come the last value of each of its expressions since its start, MPE's initial values
included, except where a point at the position itself plays there. In `midi.capture` they come before the note-on, as a
note's initial values do. Without note chasing neither the note nor its expression plays. A note's poly pressure points
go with it the same way. The other MIDI expressions are messages for the whole channel, so of each message the
channel's latest point since the note's start counts, also one of another note; where several notes sound on a
channel, it comes once, with the first of them that it counts for. Control changes and pitch bends follow
their own chase settings too (`midi.chaseControllers`, `midi.chasePitchBend`), and data entry and the parameter numbers
aren't chased, as with controller events. Where the track's parts changed the same message after the point, the point
isn't sent. A note whose expression doesn't fit into the sequencer's events of a block any more starts with it in the
next block, where the channel's messages come again.
The command thread indexes the points by note pitch or channel and expression
(`MidiSequence::chasedExpressions`), so the audio thread finds each value by binary search.

**Through the MIDI effects** (#1516). The arpeggiator and the chord generator play a note's common expressions and poly
pressure on the notes they make of it, as the transformer does ([midi-effects.md](midi-effects.md)). The other MIDI
expressions pass as the channel's messages they are.

The acceptance test plays MPE into a dummy MIDI port set to MPE's lower zone, records it and plays it back to the note
probe, comparing what the instrument gets with what was played (`tests/mpeinput_tests.cpp`). Its other tests check
`midi::MpeInput` with the lower and upper zone, both zones at once, channel rotation, Send Initial Value and without Use
for Tuning, the dimensions' MIDI Messages and Note Expression Assignments (tuning from a controller, volume, pan, none,
MIDI PolyPressure, two dimensions of one message) and the room a message needs; the setup's JSON and its 64 bits, also
with both zones and MIDI PolyPressure; a detected LinnStrument's input listed with its preset, which plays, and its
settings kept against the preset; `midi.activity` taking each port's messages once while `midi.activityListen` is on,
without system real-time messages, announcing them and staying out of the log; with a running dummy device, the engine
announcing input as `midi.activity` on its own, dropping what came before the device started and announcing nothing
while nobody listens; that `midi.setPort` sets a port's setup, which `midi.ports` lists and `midi.portSettings` keeps
(whose schema lists every `mpe` member), with X's own assignment kept under Use for Tuning and Tuning for X turning it
on; that an MPE port with a pitch range of 24 plays to the instrument as note expression while another port plays its
pitch bend as it is; that `midi.setPort` sets both zones, whose notes play to the instrument as note expression while
the masters' messages play as they are; that a port whose pressure is MIDI PolyPressure plays to the instrument as the
notes' poly pressure; that the expression follows its note through a track that transposes and a MIDI track with a MIDI
channel, also after its note-off, also on the track's MIDI channel, and is dropped for a key whose note is filtered by
velocity, a muted drum sound, a remote trigger key and a key held before the track got the input, while another
channel's note that plays gets its own; that a released key's pressure reaches nothing once another key started its note
again; that `midi.inject` waits for room for a message's points to 120 notes; that a changed setup starts a port's state
afresh while the note that sounds still ends; that `midi.inject` plays through an MPE setup; and that recording and
retrospective recording record the upper zone and channel rotation as the notes' expression. `tests/logical_tests.cpp`
checks the expression through the input transformer, also that it drops a released key's expression once another key
starts its note, and `tests/vst3_adapter_tests.cpp` a released note's expression in the VST3 adapter.

## In the key editor

The key editor (#1512, pp. 1303, 1308-1311, [key-editor.md](key-editor.md)) shows and edits the notes' expression
through `note.replaceExpression` only. Its view has three settings, which `editor.set` changes and `editor.get` reports:
`showExpression` (Show Note Expression Data), `expressionDoubleClick` (Double-Click Opens Note Expression Editor), both
off by default and toggled by toolbar buttons, and `expressionType`, the expression the editor edits, `tuning` at
first.

Parameter Selection also offers the MIDI expression kinds (#2207): Pitchbend, Aftertouch, Poly Pressure and CC 0 to CC
127. Their editor and overlay use 0-1, with pitch bend centered at 0.5. Drawing, erasing and editing several selected
notes use the same commands and undo steps as the common expressions. The MIDI kinds are listed by default; their
track's inspector visibility and Parameter Color settings apply as for the common expressions
([note-expression-setup.md](note-expression-setup.md)).

- **Overlay** (p. 1303). With Show Note Expression Data each point of a note is a line over the note box, from the point
  to the type's next one (or the note's end) at its value, as playback holds a value until the next point. The values go
  from the box's bottom to its top: tuning from -48 to 48 semitones, MPE's pitch range (values beyond show at the edge),
  volume from 0 to 4 and the others from 0 to 1. Expressions that the note's track hides (#2120,
  [note-expression-setup.md](note-expression-setup.md)) have no lines, and the others take their track's Parameter
  Colors. A step narrower than a pixel of the note display joins the next ones until it is as wide, at the last one's
  value, so that a recorded note with a point every few milliseconds is a line per pixel at most, not hundreds of
  elements (#1671). The lines are built again when a pixel has a quarter more or fewer ticks than they were built with:
  after an editor's first layout, as the editor window or the lower zone resizes and as the project window zooms, but
  not on every frame of a scroll across a tempo change, which changes the in-place editor's ticks per pixel a little
  (#1716). The quarter counts once the window's update has laid the lines out with the ticks they were built for; before
  that, as when the lines first show, they are built again for any other ticks. They are built for the box the last
  layout gave the notes, which need not be the window's: the editor window's first layout, before the left zone has its
  size, gives the notes about a tenth more room (#1768). Each editor's lines follow the update of its own window. The
  drum editor shows no overlay, as it has neither the buttons nor the expression editor, also with Show Note Length.
- **Expression editor** (pp. 1308-1311). With Double-Click Opens Note Expression Editor a double click on a note with
  the object selection tool opens the editor instead of deleting the note: on the note, or on the selected notes if it
  is one of them. It lies over the note display from the first selected note's start to the last one's end, centered on
  the row of the note double-clicked and kept inside the note display at the top and bottom rows, never narrower than
  its button, and it stays there as the pitches zoom; it shows their points of the chosen expression the same way. On
  notes narrower than its button it spreads their time over its whole width, so that its lines no longer lie over the
  notes' time behind it and join their steps by the note display's coarser pixels, and only where it would end past the
  note display's right edge it moves left to stay inside (#1713), so that an in-place editor's keeps still as the
  project window scrolls (#1746); a window or zone that changes its width places it again. Its button at the top left is
  Parameter Selection, a menu of the expressions that the selected notes have points of or their tracks' note expression
  setups show (p. 1309, [note-expression-setup.md](note-expression-setup.md)), all 138 kinds by default. In it the draw
  tool draws a point where it clicks, and a drag draws points along the way where the value changes (not one per mouse
  position), replacing those of the expression in the range it went over; at the right edge it draws at the last note's
  last tick. With Shift, tuning goes in semitone steps (Vertical Snap). The erase tool deletes the points of the
  expression it is dragged over, a click those within a few dp: it is GNUbase's own, standing in until points can be
  selected and deleted with Edit > Delete as the reference manual does (pp. 1310-1311). An edit reaches every selected
  note at the time where it happens, each note's points from its own start, and is one undo step, named "Change note
  expression" as the engine names a lone `note.replaceExpression`, also when it changes notes of several parts (#1831).
  It sends each note the gesture reached only the range it swept and the points it drew there, not the note's whole
  list: the editor reads the whole project after every change and shows the reads in order, so an edit made before the
  read of the one before it arrived starts from the project as it was before that one, and the whole list would send
  that one's points back (#1795). While the project shown may lack an edit of the editor's (one is out, or the last one
  that changed points was answered after the read of the project shown), a note that the gesture reached goes also when
  the editor's copy has no change there, as the edit before may have drawn a point there. Otherwise an edit that changes
  nothing stays in the editor, so that it doesn't count as a change of the project, as a `history.transaction` of
  several parts would. An edit that changed nothing brings no read, and the project shown lacks nothing of it, so it
  doesn't keep the editor behind (#1831). A gesture follows the mouse outside the window and ends where the button goes
  up, with what it drew. A press elsewhere in the note display closes the editor, and so does a selection without notes.
  The `.key-expression-step` lines, in the editor and over the notes, take no mouse events: a client of the UI tools
  that clicks one reaches its note or `.key-expression-area`.

**Selection and edits** (pp. 1309-1313). With the object selection tool a rectangle selects points of the edited
expression on the selected notes; pressing a point selects it and dragging moves the selected points in time and value,
Ctrl (Cmd) restricting the drag to one direction. A point at an area border comes before the smart controls there,
which take a fixed few dp of the border. Horizontal Snap (`expressionHorizontalSnap`) makes horizontal edits stick to
the grid, and One-Shot Mode (`expressionOneShot`, always on for a plugin expression marked one-shot only) makes a draw
with the draw tool set one fixed value at each reached note's start, the mouse's last value, replacing its points.
Edit > Delete and Cut remove the selected points; Copy keeps them on the expression clipboard and Paste puts them on
the selected notes, repeated in order across them, replacing only the stretch from the first to the last pasted point,
into the current expression with its range clamping the values (pp. 1311-1312). Copying or cutting notes or lane
events empties the expression clipboard, and a selection drops points a project read no longer has. The smart controls
on the editor's borders tilt and compress the corners' halves, scale and move the curve vertically on the upper border
(scaling from the curve's lowest point), scale it around the range's or its own center on the right border and stretch
it on the lower border from the curve's left edge (p. 1310). Selected points draw as a 3 dp line in the shared sheet,
until the themes color them.

The UI tests (`tests/keyeditor_ui_tests.cpp`) check the overlay's lines at their positions and values, volume's range
and tuning beyond 48 semitones at the edge, the steps narrower than a pixel joined, opening the editor with a double
click, Parameter Selection, drawing a point and a drag of points with their values, undo, the erase tool deleting only
the chosen expression's points and a click deleting one, closing it with a click, and that without the setting a double
click deletes the note. With several selected notes of two parts they check the double click opening the editor on all
of them over their span, centered on the note clicked, an edit reaching each note at its time, a drag leaving a point
where the value changes, one undo step for both parts, Vertical Snap and the editor closing when the selection empties;
the editor centered on its note while the pitches zoom; on the top row the editor inside the note display and wider than
its button, and a draw released outside the window; on a short note right of the note display's middle the editor
starting at the note; a dense note's lines a pixel each after the window's layout and a resize, a resize by less than a
quarter keeping them, and lines that first show after the window narrowed by less than a quarter, also on the box of the
layout before, built for the narrower width. They also check selecting points with a rectangle and the selected
step's 3 dp line, deleting them with Delete, copying and pasting them onto another note and into another expression,
pasting replacing only their stretch, copying notes emptying the expression clipboard, moving selected points with
Ctrl constraining the direction and Horizontal Snap, One-Shot Mode setting a fixed value at the note's start and
following a drag to the left, points at the top and bottom of the range pressed before the smart controls there, a
selection dropping points the project no longer has, the controls fitting a short note, all nine smart controls on the
editor's borders, and Trim Note Expression to Note Length and Remove Note Expression in the MIDI menu. `tests/inplaceeditor_ui_tests.cpp` checks the draw tool on a line of the editor in an in-place editor, an erase
over nothing in two parts of its track leaving the project unmodified after a draw (the in-place editor hands its key
editor the read it shows, #1831), and a dense note's lines a pixel each after its layout, kept as the project window
zooms by a tenth once the window has laid them out (the app's update task fits the in-place editors' lines, #1782) and
built again as it zooms in a step, `tests/drumeditor_ui_tests.cpp` that the drum editor has neither the buttons, the
overlay nor the editor, and `tests/keyeditor_tests.cpp` the settings as view state. `tests/noteexpression_ui_tests.cpp`
makes four edits on notes of two parts before the UI hands on any answer of the engine, an erase of a point, two draws
and an erase of the last point drawn, and checks that the engine keeps all of them, as four undo steps of one name, and
that an erase where there is nothing to erase then leaves the project unmodified; that an erase made after a draw was
answered, while the editor still shows the project read before it, deletes the point drawn (#1795); and that an erase
that changed nothing, answered after the read shown, doesn't keep the editor behind (#1831).
`tests/noteexpression_tests.cpp` checks `note.replaceExpression`: the span with both ends, the other expressions and
the points outside it kept, the order, edits made from the same state all kept, a note named twice, one undo step, a
change of nothing leaving the project unmodified, its refusals changing nothing and the shared copies following it; and
the bound of point positions in `note.add`, `note.set` and `note.replaceExpression`, and loading cutting them there. It
also checks `noteExpression.trim` and `noteExpression.remove` with a note's release phase, a part's notes and a note
selection, and that they record undo steps only when they change points.

`tests/expressionchase_tests.cpp` checks the expression a jump into notes sends, for several block sizes: its values and
order, a point at the position, an earlier note of the same pitch, no note chasing, the MIDI expressions with another
note's points, the part's own events and the chase settings, drum sounds on outputs of their own, a full block, and
50 notes with 20 control changes of their channel. It also checks a start, a locate and a cycle jump in the engine, the
MIDI effects' notes with the expression they come with, the pitches that chords share, and chased notes through chord
generators and arpeggiators, of two MIDI tracks into one instrument and of another instrument track, with one and four
processing threads.

`tests/dawproject_expression_tests.cpp` checks the notes' expression in `project.xml`: types, units, times and
interpolation as written, a note without any and what is left out; loading with GNUbase's entry, without it and after a
change by another application; units, time units with a tempo change, ramps, points before the note's start, odd and
missing values, hidden notes, a linear track, and the limit of what ramps add with its warning.

`tests/noteexpression_tests.cpp` also checks `plugin.noteExpressions` with the test synth's common and own
expressions, a note carrying a plugin's own expression through `note.add`, `note.replaceExpression`, the project
file, a split and an unclamped load, and that a wrong plugin id or name is refused; `tests/keyeditor_ui_tests.cpp`
checks the expression editor's overlay, Parameter Selection, label and draw range for a plugin instrument's own
expression, `tests/expressionchase_tests.cpp` that a plugin's own expression plays and is chased by its id, and
`tests/plugin_api_tests.cpp` the test synth's `NoteExpressions` extension.
`tests/noteexpression_tests.cpp` also checks every MIDI controller and the three other MIDI expression kinds through
`note.add`, `note.set`, `note.replaceExpression`, undo and a saved project; atomic rejection of invalid points and
clamping on load; playback's message bytes, timing, transposed poly pressure and track channel, the expression bypass
and points at or after the note's end; and held values preserved when a note is split, glued or its start resized.
`tests/midioutput_tests.cpp` checks that CC, pitch bend, aftertouch and poly pressure follow a drum note to its sound's
port after transposition, with another sound on the same played key and channel at the track's output. The MIDI take
builder keeps all 131 MIDI kinds and ignores unknown kinds and points for keys without a sounding note.
`tests/keyeditor_tests.cpp` selects every MIDI kind through editor.set without changing the project;
`tests/noteexpression_ui_tests.cpp` selects the MIDI kinds, draws and erases their points on two notes and checks their
0-1 values and overlays.

## Not yet

- In the expression editor (pp. 1309-1313, #1655 until they get tickets of their own): Change Editor Size, the value
  at the mouse (Parameter Range), the Line tool, repeating selected points (Alt-drag), choosing the expression by a
  click on its curve, which needs the other expressions' curves in the editor and a hit test by position (p. 1311),
  the Left and Right Arrow and Tab keys to step through the notes, setting the release phase (Change Release Length)
  and a key command for Double-Click Opens Note Expression Editor (p. 1308); the overlay's display size slider and
  Acoustic Feedback (p. 1303). The themes don't color selected expression steps (`.key-expression-step.selected`)
  or draw the smart controls' cursors yet; the shared sheet draws a selected step as a 3 dp line.
- What the inspector's Note Expression section doesn't have yet: [note-expression-setup.md](note-expression-setup.md).
- The Note Expression Assignment's Preferred and Alternative rules (Expression Name Contains, Note Expression Number, As
  Recommended by Instrument, p. 1299), and renewing the assignments when the instrument or its preset changes (p. 1298,
  #1829): they choose among a plugin's own expressions and need to know which expressions an instrument has, which need
  #1516; with the seven common ones and MIDI PolyPressure the assignment is what the page sets. More known MPE
  devices, which are detected by their port's name only.
- The toolbar switch that records expression for a selected note from MIDI input (pp. 1303, 1308), the dialog that sets
  which MIDI messages record as expression (pp. 1314-1315), and a release phase for the notes recorded while the sustain
  pedal is held (p. 1305).
- Per-note MIDI 2.0 packets from the engine to hosted plugins, and expressions that hosted plugins send, which their
  slot drops (#1516).
- After a jump, the control changes and pitch bends that the points of notes that have ended left on their channel, and
  a MIDI expression of a note against a later event of the same message on another track that plays to its
  instrument, or in an automation lane of its track: the chased value comes after the lane's and wins until the lane's
  next point. A later event of the parts always keeps the point from being chased, but isn't always chased itself:
  channel and poly pressure never are, and with `midi.chaseBeyondParts` off only the events of the parts under the
  position. Then neither value is sent.
