# Info line and inspector

The project window's info line and the basic sections of its inspector (#89, reference manual pp. 72, 76–79,
167–188): the info line shows the selected event or part and edits it, the inspector in the left zone shows the
selected track. Both are clients of the engine like the track list: they read the project the event display last read
(`EventDisplay::project`) and send engine commands, so whatever another client changes shows at once, and MCP and Lua
make the same changes with the same commands.

## Info line

`ui::InfoLine` (`src/ui/infoline.h`) fills the strip `#info-line` (`resources/ui/project.rml`), which Set up Window
Layout and Mod+I show and hide ([docking.md](docking.md)). It follows the event display's selection and asks
`event.get` for the selected events and parts; the one that starts first shows (p. 72).

```
#info-line.info-line          .empty without a selection, .multiple with more than one selected
  .info-empty                 "No Object Selected"
  .info-field[info-field=…]   a label and its control, a section of the set infoLine (section=…)
    span.info-color           the event's color, its own or else its track's, as background-color and in its
                              attribute color, neither for the default color
                              (#1316, themes.md)
    textdisplay[field=name]   the name of a part, or of an audio event: its own, or its clip's while it has none
    textdisplay[field=start], [field=end], [field=length]   in the ruler's time format
    select[field=topTrack], [field=bottomTrack]             a selection range's top and bottom track
    textdisplay[field=pitch]  a note's pitch as a name (an in-place editor's notes, below)
    valuefield[field=volume]  audio events, in dB; .unavailable for parts
    button[field=invertPhase]                               audio events, checked while their phase is inverted
    select[field=extension]                                 audio events' extension (extensions.md)
    button[field=mute], button[field=lock]                  toggle buttons
    valuefield[field=transpose]                             MIDI parts, -127 to 127; audio events, -24 to 24
    valuefield[field=velocity]                              MIDI parts, -127 to 127; .unavailable for others
    textdisplay[field=releaseVelocity], [field=channel]     a note's off velocity, 0-127, and channel, 1-16
    span[field=rootKeyTranspose]                            what the project root key adds, "(+2)", empty for 0
    select[field=rootKey], button[field=globalTranspose]    of MIDI parts, audio events and audio parts' events
    textdisplay[field=value], button[field=terminator]      an automation point's value and Terminator (Yes/No)
```

- **Editing** (p. 72). A double click edits a display or the volume as text, Enter takes it; mute, lock and Invert
  Phase are toggles.
  The edit goes to every selected event or part, relative to its own value: a new start moves them all by as much
  as the first one moves, a new end or length resizes them all by as much (`event.move`, `event.resize` at the end).
  A drag, wheel turns or a held arrow key on the volume, transpose or velocity go from each one's value where the
  gesture started, so that one held at its limit on the way keeps its distance to the others on the way back.
  With Ctrl (Cmd) held when Enter takes the value, every one gets the value typed: the same start, end, length or
  volume, also when it is the first one's own value. Names go to every selected part and audio event (`event.set`; an
  empty one gives an audio event its clip's again), the volume to every selected audio event (`audioEvent.set`, -144 to
  6 dB), mute and lock to all (`event.set`), and Invert Phase to the audio events among them (`event.set` `invertPhase`,
  pp. 276-277). Each edit is one `history.transaction`, so one undo restores every event; a drag, wheel turns or a held
  arrow key on the volume are one undo step too ([edit-history.md](edit-history.md), gestures).
- **Transpose and Velocity** (p. 1107): a MIDI part's transpose in semitones and velocity offset, which add to the
  track's MIDI modifiers ([midi-modifiers.md](midi-modifiers.md)). Like the volume they change every selected part by
  as much as the first one changes, kept from -127 to 127, or with Ctrl+Enter give them all the value typed
  (`midiPart.set` `transpose` and `velocity`). An audio event has a Transpose too (p. 420, #1555), from -24 to 24, the
  time stretcher's real-time range (`audioEvent.set` `transpose`), and no velocity.
- **Root Key and Global Transpose** (pp. 417, 421, [transpose.md](transpose.md)): a MIDI part's or an audio event's
  root key, from a drop-down list, and a toggle that is checked for Independent; both go to every selected part and
  audio event (`midiPart.set` and `audioEvent.set` `rootKey` and `globalTranspose`, #1368), `.unavailable` for others.
  An audio part has none of its own (p. 417): the fields show its first event's and set them on all its events
  (#1555); they are `.unavailable` for an empty one.
- **Positions.** In bars and beats the moves and resizes are in ticks, exact on musical tracks; in the other formats
  in samples. Lengths are typed as `formatLength` shows them, e.g. "2.0.0.0" for two bars.
- The themes give `.multiple` its own color, as the reference shows a multiple selection "in another color".
- **Setup pane** (p. 72, 1575). A right click on the info line opens its setup pane `#info-line-setup`, which shows,
  hides and orders its fields, the sections of the set `infoLine` ([docking.md](docking.md)), with presets, Show All
  and Reset All. A field the selection doesn't have is `.unavailable`, not `.hidden`, so it doesn't show while the
  setup pane has it shown, and a field hidden there stays hidden whatever is selected. Its buttons name the fields as
  the info line does, Description and Position with markers selected. `AppUi` hands the info line to
  `Docking::arrangeSections` once `ui::InfoLine` has filled it.
- **While hidden** it doesn't ask for the selection; it asks once it shows again.
- **Markers** (p. 430). `AppUi` gives the info line the markers selected on the marker tracks
  (`ui::MarkerLines::selection`, [markers.md](markers.md)). When that selection changed last, the info line has the
  class `markers` and shows the first selected marker in timeline order: its description (`field=name`, labelled
  Description) and position (`field=start`, labelled Position), and for a cycle marker its end and length; volume,
  mute and lock are `.unavailable`. Edits go to every selected marker as one `history.transaction` of `marker.set`s, as for
  events: relative to the first one's value, or with Ctrl+Enter the same value for all. A new position sends only
  `position`, so that a cycle marker keeps its length in its track's time base, also across a tempo change; end and
  length change the cycle markers, a length typed with Ctrl+Enter counted from each marker's own start. The project
  window selects events or markers: selecting an event deselects the markers (`AppUi`, `MarkerLines::deselect`), a
  marker clicked deselects the events. Markers that go from the selection, such as removed ones, don't bring the info
  line back to the markers from an event shown. A selection that names only markers the project no longer has shows
  `.empty`, until the marker lines drop them.
- **Arranger events** (p. 405). The arranger events selected on the arranger track's lane show the same way, with the
  class `arranger`: name (labelled Name), start, end and length, edited with `arranger.set`
  ([arranger.md](arranger.md)).
- **Chord and scale events** (pp. 1331, 1333, #3372). The chord or scale event selected on the chord track's lanes shows
  the same way, with the class `chords`: its position, a chord event's `chord` and `voicing` and a scale event's
  `scaleRoot` and `scaleType`, edited with `chord.set` ([chord-track.md](chord-track.md)).
- **Automation points** (p. 881, [virgin-territory.md](virgin-territory.md)). When the event display's selected
  automation points changed last (`EventDisplay::selectedPoints`), the info line has the class `points` and shows the
  first one in time: its position (`field=start`, labelled Position), its value in the parameter's unit and Terminator,
  Yes or No; its other fields are `.unavailable`. Edits go to every selected point as one `history.transaction` of
  `automationPoint.set`s, one per lane: position and value relative to the first one's, or with Ctrl+Enter the value
  typed for all, values kept in each parameter's range (`automationLane.targets`); Terminator goes to all, which ends
  the curve at each point up to the next one, a gap. Selecting events deselects the points, and the other way round.
  While Trim is on, a volume lane's points are its trim curve's (p. 888): the value is a change in dB, and Terminator is
  hidden ([automation-tracks.md](automation-tracks.md), #2485).
- **An in-place editor's notes** (p. 1259, [in-place-editor.md](in-place-editor.md)). When an in-place editor's
  selection changed last, the info line has the class `notes` and shows its first selected note as that editor's own
  info line shows it ([key-editor.md](key-editor.md)): start, end and length in bars and beats, the pitch as a name such
  as C3, the velocity 0-127, the off velocity, the channel 1-16 and the attributes (the Articulations field of
  [articulation-maps.md](articulation-maps.md), whose pop-up menu `#info-line-articulations-menu` the info line makes
  in its own document and takes away with it, as the key editor's, and which lists the map's, #3381); its other fields
  are `.unavailable`. The field's menu reads the notes from the project when it chooses, as an undo or another
  editor's edit may be ahead of the notes the info line last showed: the attributes the choice leaves are the
  project's, not an older list with the chosen one in place of its group's. A field emptied with Delete or Backspace
  takes the attributes away, since the text field reports that as typing. It follows the editors' `editor.changed`, so
  it shows whichever editor's selection changed last, also while the editor's own toolbar, and with it its info line, is
  hidden.
  Edits go to every selected note as one `history.transaction` of `note.set`s per part (p. 1140): relative to the first
  note's value, or with Ctrl+Enter the value typed for every one, the channel set for all; positions are in ticks. The
  velocity field's steps work as the events' volume does: each keeps the velocity of every note it changes, by note id,
  so another note selected while the last step is out shows its own velocity and a dragged note the drag's, and wheel
  turns over the field on two selections are an undo step for each (#1550,
  [ui-engine-binding.md](ui-engine-binding.md)). An event or part selected in the project window, an empty selection in
  the editor or the editor closing gives the info line back to what was selected before.
- **Time signature events** (pp. 163, 321, [signature-track.md](signature-track.md)). While the project window's
  signature lane has time signature events selected, the info line has the class `signatures` and shows the first one
  in timeline order: its signature (`field=name`, labelled Sign.), its bar (`field=start`, labelled Bar) and the click
  pattern it clicks (`field=clickPattern`, labelled Pattern), a button that opens the Click Pattern Editor on the
  event's own pattern. Its other fields are `.unavailable`. Selecting an event, a marker or an arranger event gives
  the info line back to it.
- **The selection range** (pp. 287-288, #1910, [range-editing.md](range-editing.md)). When the event display's selection
  range changed last (`EventDisplay::range`, made with the range selection tool or, with the selection tools combined,
  the object selection tool), the info line has the class `range` and shows the range: its start, end and length in the
  ruler's time format, labelled Range Start, Range End and Range Length, and its top and bottom track, drop-down lists
  of the display's tracks; its other fields are `.unavailable`. Edits set the range (`EventDisplay::setRange`), not the
  project, so they are no undo step: Range Start moves the start and Range End the end, each at most up to the other,
  and Range Length moves the end. Top Track and Bottom Track take the tracks between the chosen one and the range's edge
  in or out, as the top and bottom nudges take them one by one, but not past the other edge. Another tool takes the
  range away and gives the info line back to the selected events.

## Inspector

`ui::Inspector` (`src/ui/inspector.h`) fills the Inspector panel of the left zone (`AppUi`, the panel `inspector`,
Show/Hide Left Zone or Mod+Alt+L, Alt+I). It shows the first selected track of the track list (pp. 76–77); without
one it has the class `empty` and says "No Track Selected". The left zone's Editor tab (the panel `lowerEditorInspector`,
p. 77) is the lower zone editor's inspector instead, which [midi-editors.md](midi-editors.md) describes: empty while
no editor is displayed in the lower zone.

```
.inspector                         contextmenu #inspector-setup
  span.inspector-color             the track's color as background-color and in its attribute color, neither for the
                                   default color (#1316, themes.md)
  textdisplay.inspector-name       the track's name: a double click renames it (track.set name)
  .inspector-sections[sections=inspector]
    [section=basics]               mute, solo, read, write (.writing), listen, record, monitor, freeze, timeBase, lock,
                                    editInPlace (button[control]),
                                   button.inspector-retrospective (MIDI and instrument tracks, its pop-up menu
                                   #inspector-retrospective-menu); volume (dB), pan (-100 to 100), or on MIDI tracks
                                   midiVolume and midiPan (0 to 127)
    [section=routing]              select[control=input] (audio tracks), select[control=output]; MIDI tracks:
                                   select[control=device], textdisplay[control=bank], select[control=program];
                                   instrument tracks: select[control=instrument], button.inspector-edit-instrument,
                                   select[control=program];
                                   MIDI and instrument tracks: select[control=inputTransformer]
    [section=devicePanel]          MIDI tracks with a device: a panel of it (select[device-panel=choose]),
                                   button[device-panel=open] and .device-controls ([midi-devices.md](midi-devices.md))
    [section=pre]                  audio channels, hidden by default: .strip-row of valuefield[param="pre.gain"],
                                   button[param="pre.phase"], button[param="pre.lowCut.on"],
                                   select[param="pre.lowCut.slope"], valuefield[param="pre.lowCut.frequency"] and the
                                   high cut's on, slope and frequency, with the mixer's channel.set paths
    [section=eq]                   audio channels, hidden by default: .strip-row of button[param="eq.bypass"] and a
                                   row per band: button[param="eq.bands.1.on"], select[param="eq.bands.1.type"] on
                                   bands 1 and 4, valuefield[param="eq.bands.1.frequency"], [param="eq.bands.1.gain"]
                                   and [param="eq.bands.1.q"]
    [section=strip]                audio channels, hidden by default: a .strip-row each for the gate, compressor,
                                   tools, saturation and limiter: their on buttons, their fields
                                   (strip.gate.threshold, strip.deEsser.reduction, strip.saturation.drive etc.) and the
                                   type lists of all but the gate (select[param="strip.tools.type"],
                                   strip.saturation.type etc.); [strip-module] controls show with their type only
    [section=surround]             audio channels with the surround panner, hidden by default: panner.inspector-panner,
                                   the panner's miniature view with its speaker buttons; a double click opens the
                                   panner's window ([surround.md](surround.md), p. 820)
    [section=modifiers]            MIDI and instrument tracks: button[control=modifiers-bypass], button[control=
                                   modifiers-applyTuning] and button[control=modifiers-useForAnalysis], valuefields
                                   and the random generators' and ranges' select[control=modifiers-random-0-target]
                                   etc.
    [section=midiInserts]          MIDI and instrument tracks: button[control=midiInserts-bypass],
                                   select[control=midiInserts-divider], .midi-divider[gap=0..4] (.at where the
                                   divider is) with .midi-divider-line, .midi-effect-slot[slot=0..3] (.empty, .off,
                                   .recorded above the divider, .open with its control panel): button[control=
                                   midiInserts-0-on], select[control=midiInserts-0-effect], button.midi-effect-edit,
                                   .midi-effect-panel with [control=midiInserts-0-parameter-rate] etc.
    [section=midiSends]            the same with midiSends-, button[control=midiSends-pre] and per slot
                                   select[control=midiSends-0-output]
    [section=sends]                sixteen audio sends: .audio-send[send=1..16], select[control=send-1-destination],
                                   button[control=send-1-on], button[control=send-1-preFader] and
                                   valuefield[control=send-1-level]; context menu #inspector-send-menu
    [section=noteExpression]       MIDI and instrument tracks: button[control=noteExpression-bypass], a row per
                                   expression [expression=0..6] (.selected, .unavailable when Show only used
                                   Expressions hides it) with button[control=noteExpression-visible], .expression-in
                                   and .expression-name (an asterisk before the used ones),
                                   select[control=noteExpression-input], button[control=noteExpression-learn],
                                   valuefield[control=noteExpression-max] and [control=noteExpression-min],
                                   button[control=noteExpression-recordMidi], [control=noteExpression-overdub] and
                                   [control=noteExpression-latchBuffer], button.inspector-latch-reset,
                                   button.inspector-expression-functions, which opens #inspector-expression-menu
                                   (.expression-used, .expression-all-visible, .expression-only-edited)
    [section=quickControls]        tracks with a channel (#195, [quick-controls.md](quick-controls.md)): a row per
                                   slot [slot=0..7] with select[control=quickControl-0] (the assigned parameter,
                                   No Parameter for an empty slot) and its value in .quick-control-value
                                   (select[control=quickControl-0-value] for a stepped parameter with options,
                                   valuefield otherwise); the section's context menu
                                   #inspector-quickcontrols-menu has Remove All QC Assignments (p. 1010)
    [section=chords]               MIDI and instrument tracks with a chord track: select[control=followChords]
    [section=articulations]        MIDI and instrument tracks: select[control=articulationMap],
                                   button.inspector-articulation-setup
    [section=trackVersions]        audio, instrument and MIDI tracks: textdisplay[control=versionName],
                                   .inspector-version-id, .inspector-version-indicator (.multiple on the section),
                                   .inspector-version[version] per version (.selected on the active one), and
                                   button.inspector-version-add, -duplicate and -remove
    [section=layers]               instrument tracks and the tracks of a layered instrument (#1854,
                                   [layered-instruments.md](layered-instruments.md)): .inspector-layers with an
                                   .inspector-layer[layer=<track>] per layer: its name, button.inspector-layer-remove,
                                   valuefield[control=layer-<track>-keyLow], -keyHigh, -velocityLow, -velocityHigh and
                                   -transpose; button.inspector-layer-add, or button.inspector-layers-create for tracks
                                   that aren't part of one
    [section=inserts]              audio tracks: .insert[slot=0..15] (.pre-fader, .post-fader, .empty, .bypassed,
                                   .inactive, .open with its control panel, .split with its split output on),
                                   .insert-divider[gap=0..16] (.at at the divider's place, .drop where a dragged
                                   insert lands), with
                                   button[control=inserts-0-bypass], button.insert-name,
                                   button[control=inserts-0-active], button.insert-edit,
                                   .insert-split with button[control=inserts-0-split] and
                                   select[control=inserts-0-split-left] and [control=inserts-0-split-right] (disabled
                                   while the split is off), and .insert-panel with .insert-preset-field,
                                   .insert-presets,
                                   .insert-step[step=-1|1], .insert-ab and .insert-ab-apply at its top and
                                   [control=inserts-0-parameter-0] etc.; a right click on .section-header opens
                                   #inspector-chain-menu (.insert-chain-save, .insert-chain-loads with
                                   .insert-chain-load[preset-name], .insert-chain-removes with
                                   .insert-chain-remove[preset-name]); a slot's context menu #inspector-insert-menu
                                   (.insert-menu-select, .insert-menu-last-pre, .insert-menu-remove,
                                   .insert-menu-copy, .insert-menu-paste), the preset menu #inspector-preset-menu with
                                   menuitem.insert-preset[preset-source][preset-name], .insert-preset-save and
                                   .insert-preset-delete with its .insert-preset-remove items, and the effect selector
                                   #inspector-effect-menu with input.insert-search, menuitem.no-effect (on a loaded
                                   slot) and menuitem[effect=builtin:eq] (.favorite, with svg.effect-favorite)
    [section=notepad]              textarea.notepad
```

- **Sections** (pp. 79, 168–170). Each section has a `.section-header`; a click on it closes or opens the section
  (`.collapsed`, view state), except an Alt-click on the Basics header, which opens the Choose Track Color pane
  ([colors.md](colors.md)). What a track doesn't have gets the class `unavailable` and doesn't show: the sections of
  tracks without a channel (marker and ruler tracks, folders without a group channel), record, monitor and input on
  tracks other than audio tracks, inserts, sends, the Pre, Equalizer, Strip and Surround Pan sections, and the audio
  volume and pan on MIDI tracks, which have no audio.
- **Read and Write Automation** (pp. 170–181) in Basics, on every track with a channel, are the track list's `read` and
  `write` ([track-list.md](track-list.md), Controls): R switches every automation lane of the track in one undo step and
  is disabled without lanes, W switches `track.set`'s `writeAutomation`, is `.writing` while a pass runs on one of the
  track's lanes (`automation.writing`) and then punches out with a click.
- **MIDI volume and pan** (p. 176): on MIDI tracks, Volume and Pan are the channel's `midiVolume` and `midiPan`
  (`channel.set`), 0 to 127, showing 127 and 64 while none is set. A drag, wheel turns or a held arrow key is one undo
  step.
- **Instrument** (pp. 141, 194): on instrument tracks, Routing has the track's instrument, a drop-down list of No
  Instrument and what the instrument rack's selector offers (`channel.set` `instrument`), `e` (Edit Instrument), which
  opens the instrument's editor or panel as the rack does ([instrument-rack.md](instrument-rack.md)), and Program, the
  instrument's programs (`instrument.loadProgram`), as the track list's Programs. Each choice is one undo step. On a
  frozen track both lists are disabled.
- **Basics** (pp. 170–182): the channel's switches, fader and panner, sent with `channel.set` (`mute`, `solo`, `listen`,
  `recordEnable`, `monitor`, `volume`, `pan`; S and L as in the mixer, [solo-mute-listen.md](solo-mute-listen.md)), and
  Switch Time Base (pp. 179–181, 229) on audio, instrument, MIDI, group, effect and VCA fader tracks, checked when
  linear (`track.set` `timeBase`, [time-base.md](time-base.md)). Lock on audio, instrument, MIDI, group and effect tracks
  protects the track's events from editing (`track.set` `lock`, [track-lock.md](track-lock.md)). Edit In-Place (p. 1259) on MIDI and instrument tracks
  opens and closes the track's in-place editor, checked while it is open (`editor.inPlace`,
  [in-place-editor.md](in-place-editor.md)). Extension on audio tracks is Select Extension
  (pp. 706-707, [extensions.md](extensions.md)). Freeze Channel (pp. 220, 991–993) on audio and instrument tracks opens the
  Freeze Channel Options dialog for the shown track — the active one, whatever else is selected (p. 220) — or the
  Unfreeze Channel Options dialog while it is frozen, and is checked while the track is frozen
  ([render-in-place.md](render-in-place.md)). ASIO Latency Compensation on MIDI and instrument tracks switches
  `channel.set`'s `latencyCompensation`, checked while on and disabled on other tracks and while a freeze locks the
  track ([midi-recording.md](midi-recording.md)). Retrospective Recording on MIDI and instrument tracks opens a pop-up
  menu (pp. 354-356): Insert as Linear Recording and Insert as Cycle Recording (`midi.insertRetrospective`, `cycle`) and
  Empty Retrospective Record Buffer (`midi.clearRetrospective`) for the track ([midi-recording.md](midi-recording.md)).
  Delay (pp. 171-176, #2930) on audio, MIDI and instrument tracks is the track's delay in milliseconds, earlier if
  negative (`channel.set` `delay`, [playback.md](playback.md)), disabled while a freeze locks the track.
  The volume goes up to the project's `maxVolume` (`project.set`). A drag, wheel turns or a held arrow key on the volume,
  the pan or the delay are one undo step ([edit-history.md](edit-history.md), gestures), sent step by step so that they
  are heard, one at a time; while they are on their way the fields keep their own values rather than the engine's older ones (#716,
  [ui-engine-binding.md](ui-engine-binding.md)). Record Enable and Monitor are disabled while a freeze locks them, on a
  frozen track or a MIDI track that plays into a frozen instrument track (p. 220,
  [render-in-place.md](render-in-place.md)).
- **Choices ahead of the engine** (#2230). Input and Output Routing, MIDI channel, device, bank and program, and the
  mute, record and monitor buttons send individual steps through `EngineBinding::sendStep`, keeping their chosen values
  in its `shown` record as volume and pan do. An older project read that answers after a choice cannot put the control
  back while its step is outstanding. The record names each channel, including every selected MIDI or instrument track
  changed by Shift+Alt Input Routing: another track shows its own values, and returning to a changed track shows its
  choices. Once the engine answers, the inspector follows its state again, including refused changes and changes from
  other clients. The `Any` MIDI channel and `Off` bank or program choices are kept too.
- **Refused changes.** When the engine refuses a change, such as an output that would make a routing loop, the
  inspector shows the channel as it is again.
- **Routing** (p. 168): what an audio track records from, an input bus or an output bus, group or effect channel whose
  audio doesn't come back to it, and where the channel plays: an output bus or a group channel, for MIDI tracks an
  instrument track's channel, a visible MIDI output port or an installed device (`channel.set` `input`, `output`,
  `midiPort` and `device`, pp. 349, 1113, [midi-output.md](midi-output.md)). Shift+Alt sets every selected MIDI track's
  output in one undo step, even when the shown track already has it. Ports use their display names; an unavailable
  selected port or removed device remains listed. Port events and device setting changes update the choices from cached
  data, without adding project reads on level-only steps. On MIDI tracks also the MIDI channel their patch, MIDI volume
  and pan go out on (Channel: Any or 1 to 16, p. 349, `channel.set` `midiChannel`, [mixer.md](mixer.md)) and the MIDI
  device, bank and program (pp. 1108, 1113, [midi-devices.md](midi-devices.md)). On MIDI and instrument tracks the Input
  Transformer (pp. 1097, 1393, [midi-rules.md](midi-rules.md)): Off, Project or Track (`channel.set` `inputTransformer`
  `mode`) and, while it isn't off, Open Panel..., which opens the project input transformer or the track's and leaves
  the mode as it was.
- **Audio Sends** (pp. 552-557, [routing.md](routing.md)): sixteen send slots on audio channels, with qualified group,
  effect and child destinations that cannot feed back, On, Pre and level. The section starts collapsed. Its context menu
  moves a send to pre- or post-fader and opens Add Effect Track to Send for the selected tracks; the destination list
  offers the latter too. Level gestures are one undo step, keep their values while the engine answers and use cached
  project events. The level field covers -144 dB through the project's maximum volume; Ctrl/Cmd-click uses the
  configured default send level. The section is unavailable on MIDI and VCA tracks. `tests/inspector_tests.cpp` covers
  these edits, default levels, child labels, feedback exclusion, folder channels, effect creation for multiple tracks,
  undo and no level-only project reads. Send level drags run at 1024x600 and 1024x684 with Basics and Routing collapsed,
  and must move the level. Constructing the project window's inspector and mixer and selecting a track must produce no
  RML parse errors.
- **Channel strip** (pp. 473–489, [channel-strip.md](channel-strip.md)): the Pre, Equalizer and Strip sections of an
  audio channel (audio, instrument, group and effect tracks and folders with a group channel), with the same settings,
  ranges and choices as the mixer's sections. The controls have the mixer's `param` paths (`pre.lowCut.slope`,
  `eq.bands.1.gain`, `strip.compressor.ratio` etc.) and send `channel.set` with `pre`, `eq` or `strip` objects, each
  changing only what it gives: a value field's drag, wheel turns or held arrow key is one undo step, and a refused
  change shows the engine's value again. The sections start hidden and are shown and hidden in Set up Sections, like the
  mixer's. MIDI and VCA channels and tracks without a channel have no channel strip sections.
- **MIDI Modifiers** (pp. 1099–1102, [midi-modifiers.md](midi-modifiers.md)): Bypass, Transpose, Velocity Shift,
  Velocity and Length Compression as numerator and denominator, Random 1 and 2 with their target and minimum and
  maximum, Range 1 and 2 with their mode and minimum and maximum, and last Hermode Tuning's Apply Tuning and Use for
  Analysis switches, sent with `channel.set` `modifiers`. Each control is named after what it changes: `modifiers-` and
  the key, then the index of a pair and the field of a generator or range (`modifiers-velocityCompression-1`,
  `modifiers-range-0-minimum`). Random positions and lengths show in ticks of 480 to a quarter note, up to 480 either
  way; a range's fields show note names from C-2 to G8 for the pitch modes and numbers from 0 to 127 for the velocity
  modes, and take either; the other values as `channel.set` takes them. A drag, wheel turns or a held arrow key on a
  value are one undo step, and a value the engine refuses, such as a minimum above the maximum, shows as it is again.
- **MIDI Inserts and MIDI Sends** (pp. 1104-1106, [midi-effects.md](midi-effects.md)): Bypass, the inserts' divider (the
  slots above it are recorded, marked at their side; a line between the slots that is dragged to another place, p. 1105,
  or chosen from a drop-down list; a drag ends without moving it when the inspector shows another track before it ends,
  also one without a channel), switched-off slots dimmed, and the sends' Pre/Post MIDI Modifiers and Inserts, and per
  slot Activate, Select Effect Type (No Effect and the active effects of `midiEffect.list`), the sends' output (Track Output
  or another instrument track or a visible MIDI output port) and the edit button, which opens and closes the effect's
  control panel below the slot: a drop-down list for each parameter with options, a value field for the others, sent
  with `channel.set` `midiInserts` and `midiSends`. An effect chosen is on and its control panel opens (p. 1105). A
  drag, wheel turns or a held arrow key on a value are one undo step. A right click on a parameter of the panel adds it
  to the track's quick controls (p. 1009, [quick-controls.md](quick-controls.md)).
- **Note Expression** (pp. 1300-1304, [note-expression-setup.md](note-expression-setup.md)): Bypass, the expressions
  with their visibility in the key editor and their inputs' short names in the In column, the selected one's Parameter
  Details: Input, MIDI Learn and its Max. and Min. Value, and Show Additional Functions: Show only used Expressions,
  Make all Expressions visible and Make only edited Expression visible, sent with `noteExpression.set` (`hidden` for
  the visibility).
- **Quick Controls** (pp. 1007-1010, [quick-controls.md](quick-controls.md)): a row per slot with the parameter assigned
  to it, chosen from the track's channel's parameters (`quickControl.assign`, No Parameter clears the slot), and its
  value: a drop-down list of the options for a stepped parameter, a value field for the others, sent with
  `parameter.set`, where a drag, wheel turns or a held arrow key are one undo step. A right click on the section
  header opens its context menu with the Presets submenu (the user's quick control presets to load, Save Preset...,
  Rename and Remove, p. 1011), Show Automated QC Assignments (pp. 1012-1013), Get Default QCs from Plug-in
  (`quickControl.loadDefaults`, p. 1010, disabled on a track that plays no instrument) and Remove All QC Assignments
  (`quickControl.clear`). A Ctrl+click on a slot's list opens the selector of all automatable parameters, with the other
  tracks' in its Mixer folder (p. 1012). Above the slots, R and W switch reading and writing of the assigned
  parameters' automation lanes (p. 1007) and Learn turns on QC Learn Mode (p. 1009). The slots and the
  parameters are read with `quickControl.list` and `parameter.list` whenever the track shown or the project read
  changes.
- **Chords** (pp. 1338-1340, [chord-track.md](chord-track.md)): MIDI and instrument tracks' Follow Chord Track
  (`chord.follow` `mode`), with Single Voice its voice and master, This Track's Voicings, with Voicings its Start Voicing, and Live Input, and audio
  tracks' Follow Chord Track, which is Off or Single Voice with its voice, This Track's Voicings and master, while the
  project has a chord track. The first mode chosen for a track opens the Follow Chord Track dialog.
- **Chord Track** (pp. 1329, 1333-1335): the chord track's Adaptive Voicings, Automatic Scales, Acoustic Feedback,
  voicing library and subset, Octave Offset, the piano's Custom Voicing options and range, and Shift Chords
  (`chord.setTrack`).
- **Arranger Track** (pp. 405, 409-411, [arranger.md](arranger.md)): the arranger track's Open Arranger Editor beside
  the header, the Current Arranger Chain and Arranger Events lists, whose arrows play a step and trigger an event, with
  the one playing highlighted, Jump Mode, renaming a step's event with Alt and a double click on its name, a step's
  repeats (a double click types them) and repeat mode, and Remove Touched on a step's context menu.
- **Articulation Map** (pp. 1263, 1286, [articulation-maps.md](articulation-maps.md)): MIDI and instrument tracks'
  map, or No Map (`track.set` `articulationMap`), and Setup..., which opens the articulation map setup for the track.
- **Track Versions** (pp. 231-232, [track-versions.md](track-versions.md)): the first selected track's active
  version, its name, which a double click changes for every selected track that has versions (`trackVersion.set`), and
  its ID, an indicator while the track has more than one version, the list of them all, in which a click activates one
  on those tracks (`trackVersion.activate`), and New, Duplicate and Delete (`trackVersion.add`, `.duplicate` and
  `.remove`), which work on them too; the engine refuses a command that names a track without versions, so the others
  in the selection are left out. Delete only while there is a version to delete.
- **Layered Instrument** (#1854, [layered-instruments.md](layered-instruments.md)): on a layered instrument's folder,
  source and layers, a block per layer with its key and velocity range, transposition and MIDI channels
  (`layered.setLayer`), Delete (`layered.removeLayer`) and Add Layer (`layered.addLayer`); on other instrument tracks
  Create, which makes one of the selected tracks (`layered.create`).
- **Inserts** (pp. 541–548, 563–564, #113, [plugin-slots.md](plugin-slots.md)): audio tracks' plugin slots, one row per
  slot, top to bottom, in the `ui::InsertRack` rack shared with the mixer strips and the channel settings window. A
  click on an empty slot's name opens the effect selector `#inspector-effect-menu`: its search field narrows the list to
  the effects whose name has the text, in any case, a star on an item marks the effect as a favorite (the user setting
  `ui.effectFavorites`) or unmarks it, which the selector lists under Favorites above all the others. Only offered
  effects show: the built-in ones `processor.list` marks `offered` and the third-party ones `plugins.get` lists as
  effects that are not hidden and are in the active effect collection ([plugin-manager.md](plugin-manager.md));
  `plugins.changed` takes them out of the open selector and brings them back, and the search keeps its focus and text
  meanwhile. A click on an effect goes to the slot the
  selector opened for: an empty row past the last plugin takes it at the end of the packed slot list (`plugin.insert`
  without an index, which the engine refuses past the last slot), and a loaded slot's effect is replaced as one undo
  step (`plugin.remove` and `plugin.insert` in one `history.transaction`); the selector of a loaded slot offers No
  Effect at its top, which removes the slot's effect (`plugin.remove`). The new effect's own editor opens if it has one,
  otherwise its control panel (p. 563). A loaded slot's name opens a third-party plug-in's own editor, and its edit
  button opens and closes that; for a built-in or external effect, and a plug-in without an editor, both open and close
  the control panel below the name: a drop-down list for each parameter with options, a value field for the others, sent
  with `parameter.set` (a drag, wheel turns or a held arrow key on a value are one undo step); a slot holding a
  third-party effect shows the parameters `parameter.list` reports for it, with the plugin's unit, once its plugin is
  ready and again after a preset load or A/B switch (p. 563). Bypass and Activate per slot are `plugin.set` `bypass` and
  `active`; bypassed and deactivated slots are dimmed. A slot's context menu `#inspector-insert-menu` selects an effect
  for the slot (the same selector, with No Effect when it is loaded) or removes it (`plugin.remove`); on a parameter of
  the control panel it also adds that parameter to the track's quick controls (p. 1009,
  [quick-controls.md](quick-controls.md)). A loaded slot's split row (#638, [plugin-slots.md](plugin-slots.md)) has the
  Split switch and the L and R destination lists: the switch sends `plugin.set` `split` with the two mono tracks the
  lists show (the first two of the offered ones while the split was off) or `split: null` to turn it off, and a list
  sends `plugin.set` `split` with its side alone, which keeps the other; the lists are disabled while the split is off
  and offer the project's mono tracks except the slot's own channel and the ones whose audio comes back to it, which
  would close a loop. At the top of a loaded slot's control panel, the Preset Management pop-up (`.insert-presets`)
  lists its plugin presets and saves, loads and removes them through `plugin.presets`, `plugin.loadPreset`,
  `plugin.savePreset` and `plugin.removePreset` ([plugin-slots.md](plugin-slots.md)), and the A/B settings switch
  (`.insert-ab`) shows the active bank (A or B) and sends `plugin.compare` to switch, one undo step each (pp. 565–566).
  Beside them are Load Previous and Load Next Program and Apply Current Settings to A and B; the slot's context menu
  copies and pastes its settings, and the section header's menu saves, loads and deletes FX chain presets
  ([plugin-slots.md](plugin-slots.md)). The field above them opens the preset browser.
- **Pre-/post-fader insert slots** (pp. 477, 544, [plugin-slots.md](plugin-slots.md)): the rack divides the channel's
  slots at `preFaderSlots` with a line (.insert-divider.at at the gap it is at). Dragging the divider, or a loaded
  pre-fader slot's context menu Set as Last Pre-Fader Slot (.insert-menu-last-pre, disabled on a post-fader slot), sends
  `channel.set` `preFaderSlots`, one undo step; rows above the divider are `.pre-fader`, those below it `.post-fader`.
- **Moving and copying inserts** (pp. 546-547, [plugin-slots.md](plugin-slots.md)): a loaded slot's name is dragged to
  another slot, with Alt to copy the effect.
- **Notepad** (p. 168): the channel's notes. What is typed goes to the engine when the field loses the focus, also
  with Escape (`channel.set` `notes`, one undo step). When another track shows while the notepad or the name is being
  edited, the edit is taken first, for the track it started on. When another client replaces the project
  (`project.reset`) the edits in progress are dropped, in the info line too, since the new project's tracks, channels
  and events may have the same ids. The notepad and the name keep their arrow keys, also at the first and last line
  ([key-commands.md](key-commands.md)), so that they don't select another track. The mixer's notepad (p. 497,
  [mixer-window.md](mixer-window.md)) shows the same notes.
- **Signature Track** (pp. 163, 183, 321, [signature-track.md](signature-track.md)): on the signature track, a
  section that lists every time signature event with its bar, its signature and the click pattern it clicks, its own
  or else the project's for its signature, else the default one. A double click on a bar moves the event
  (`signature.set` `to`, bar numbers from 1; the first event's bar field is disabled) and on a signature changes it
  (`signature.set` `numerator` and `denominator`), one undo step each and keeping the event's click pattern; invalid
  text and edits the engine refuses show the event's values again. A double click on a pattern opens the Click
  Pattern Editor on that event, whose edits give it a pattern of its own, one undo step each. The section is
  unavailable on the other tracks.
- **Set up Sections** (p. 167): a right click on an empty area of the inspector (not on a control, the inserts or the
  notepad, which have an empty `contextmenu`) opens the setup pane `#inspector-setup`, which the
  docking system fills with a toggle per section: it shows and hides sections, and dragging one onto another reorders
  them, with Show All, Reset All and presets. The choice is the user setting `ui.layout`, under the set `inspector`,
  the presets `ui.setupPresets` ([docking.md](docking.md)).

## In the engine

- **Notes.** `channel.set` `notes` is a channel's notepad text; `project.get` has it with the channel. In DAWproject it
  is the channel's `comment` attribute, so it comes back from `project.xml` without GNUbase's entry too.

## Not yet

The info line's other fields (offset, fades, snap point; audio events' global transpose and root key), hiding fields
from its context menu, and its own modifier setting (Preferences, Editing - Tool Modifiers); the inspector's other
sections (chords, articulations, the equalizer's curve display, fader, cue sends, remote controls), send panners and
their link to the channel panner, send automation (#108), the folder track inspector's list of the tracks inside, the
editor tab and the tempo and marker track inspectors, Expand Sections Exclusively, and the Channel zone's channel strip
(#107). Set up Sections for the inspector in a window of its own, where `#inspector-setup`, which is in the project
window's document, doesn't open, waits for #517.

## Checks

- `tests/document_tests.cpp`: notes on audio and MIDI channels, with undo, and a value that isn't text refused.
- `tests/dawproject_tests.cpp`: notes saved and loaded, also from `project.xml` alone.
- `tests/signaturetrack_ui_tests.cpp` covers the Signature Track section's rows, patterns, bar and signature editing
  and the info line's Sign., Bar and Pattern fields, each opening the Click Pattern Editor on the event's own pattern
  in one undo step and closing on deselecting the event.
- `tests/inspector_tests.cpp` drives the app's project window with `ui::Automation`: the info line of one and of two
  selected parts, start, length (relative and with Ctrl+Enter absolute, also with the first part's own value, after
  which an edit taken by leaving the field is relative again) and end edits with undo, name, mute and lock for every
  selected part, changes from another client, an audio event's volume, an untouched Ctrl+Enter on it giving three events
  the first one's in one undo step, a volume drag that holds one event at 6 dB and comes back, the parts' transpose and
  velocity (relative, kept in range, with Ctrl+Enter, also on the first part's own value, undo, a drag that holds one at
  its limit and comes back, hidden for audio events), and asking only while it shows; a marker selected on the marker
  track with each field edited, two markers changed relatively and with Ctrl+Enter in one undo step, and an event
  selected after it, the setup pane naming the fields as the info line does; a marker clicked again after a part,
  Ctrl+Enter on the first marker's own position with a part shown before, a selection naming removed markers, and an
  untouched Ctrl+Enter on the position of three markers giving them the first one's in one undo step; the inserts'
  effect selector with its search and its favorites (starred, under Favorites, kept in `ui.effectFavorites`), an effect
  chosen into a slot with its control panel open, a parameter typed into it, bypass and deactivate per slot, a click on
  the loaded slot's name closing and opening its panel, another effect selected above a loaded one and a slot removed
  from its context menu, and no removal offered for an empty slot; a note selected in an in-place editor with its fields
  shown and edited, pitch relative and with Ctrl+Enter, velocity, channel and start, a part selected after it, its
  editor deselecting and closing; the Articulations field of an in-place editor's notes, typed for every selected note
  in one undo step with a warning sign for a name the track's map doesn't have, its pop-up menu choosing one in place of
  its group's, an empty field emptied with Delete taking them away, and the field's menu in a floating info line's
  window, which that info line makes itself (#3381); two automation points selected with their position, value and
  Terminator shown, position and value relative and value with Ctrl+Enter kept in range, Terminator set on one point in
  one undo step and cleared again, and an event and a marker selected after them showing their Name field; the
  inspector's buttons, volume and pan both ways, the output from another client and from the drop-down list, a refused
  output, an output list without the channels that would close a loop, the inserts' slots with a bypassed one, the
  notepad, renaming, notes and a name being typed when another track is selected and when another client loads a
  project, arrow keys in the notepad and the name, closing a section, hiding one in Set up Sections and opening it only
  from an empty area, and what a group and a marker track don't have; the info line's and the toolbar's setup panes, a
  hidden field staying hidden when the selection shows again and Show All leaving an unavailable one out; the MIDI
  Modifiers section's bypass, Apply Tuning and Use for Analysis, values, a fraction's denominator, a generator's target
  with positions in ticks, the range fields' note names and numbers for pitch and velocity ranges, a range the engine
  refuses, changes from another client with undo, and an audio track without it; the MIDI Inserts and MIDI Sends
  sections' effect, a parameter from a drop-down list and from a value field, on, bypass, the divider from the list and
  dragged in one step, a drag dropped when the inspector shows another instrument track or a marker track, the control
  panel opened and closed, a send's output and Pre, changes from another client with undo, and an audio track without
  them; the Note Expression section's bypass, an expression's input chosen and its range typed, its In column, and MIDI
  Learn taking a controller from a MIDI input, not from one outside all MIDI inputs, and ending when another track
  shows, with undo. A drag of the inspector's volume up to the project's maximum, wheel turns on the pan and a drag of
  the info line's volume are one undo step each, and a MIDI modifier and a part's transpose dragged back to where they
  started while the engine answers late end there. The info line's volume step that the engine refuses, one of the two
  selected events being gone, shows in the command log, leaves no undo step and shows the engine's value again. While a
  dragged note's last velocity step is out, another note selected in an in-place editor shows its own velocity and the
  dragged one the drag's; wheel turns on the velocity of one note, then of the next with the mouse still over the field,
  are two undo steps.
- `tests/inspector_tests.cpp`: Read and Write Automation both ways, following another client and showing a write pass; a
  MIDI track's volume and pan, edited, undone and following another client; and an instrument track's instrument and
  program chosen, undone and following another client, its panel opened, and both lists disabled while it is frozen.
- `tests/inserts_ui_tests.cpp`: the insert rack's effect control panel switches a slot between its A and B settings with
  `plugin.compare`, shows the active bank on its A/B switch, keeps each bank's parameter values, and follows undo; a
  slot holding a scanned third-party effect shows and edits its reported Gain through `parameter.set`, follows another
  client's change and undo, names the parameter for Quick Controls in its context menu, and shows the value a loaded
  preset brings.
- `tests/rangeinfoline_ui_tests.cpp`: the info line of a selection range, its labels and fields and the others
  unavailable; Range Start, Range Length and Range End setting the range with no undo step, a start past the end and an
  end before the start changing nothing; Top Track and Bottom Track taking tracks in and out, not past the other edge;
  and another tool giving the info line back to the selected part with its own labels.
- `tests/quickcontrols_ui_tests.cpp`: the Quick Controls section (#195, [quick-controls.md](quick-controls.md))
  assigning parameters to slots from the drop-down lists, its value field and options list changing them in one undo
  step, No Parameter and Remove All QC Assignments clearing the slots, the Presets submenu saving, loading, renaming and
  removing a preset, a Ctrl+click assigning another track's parameter, the section unavailable on a track without a
  channel, another client's assignments and values showing, R and W, Show Automated QC Assignments, QC Learn Mode, an
  effect parameter's Add to Quick Controls and Get Default QCs from Plug-in.
- `tests/mixerwindow_tests.cpp`: a drag of a mixer fader is one undo step.

The freeze test in `tests/inspector_tests.cpp` freezes a track through the inspector's Freeze Channel button, unfreezes
it through its Unfreeze Channel Options dialog, and checks that Record Enable and Monitor are disabled on the frozen
track and on a MIDI track that plays into it, while a track the freeze doesn't lock keeps them.

The channel-choice regression test in `tests/inspector_tests.cpp` holds the engine before an older project read and
again before the choice, then lets the read answer. Each listed control keeps its choice, also after another track shows
in the same control; Shift+Alt Input Routing keeps the choice for every changed track. A device patch changes bank and
program together, and MIDI channel, bank and program also return to Any or Off while the read answers. Once the step is
answered, the engine and control agree, and a change from another client shows again. The holds and condition waits make
the ordering independent of timing. A second test chooses a stale routing option that would now close a loop: the
refused step restores the engine's output and leaves no undo step.

The MIDI output chooser tests in `tests/inspector_tests.cpp` choose ports by display name, exclude hidden ports, select
installed devices with their patches, apply Shift+Alt to the selected MIDI tracks in one undo step, reselect an already
chosen port for the other tracks, retain unplugged ports and recover their names after reconnection. MIDI send ports
are chosen and undone on both MIDI and instrument tracks.

The word-label test in `tests/inspector_tests.cpp` measures the labels of the inspector's Learn, Bypass, Pre, Root and
Fat toggles after a layout step and checks that each lies inside its button (#2492).

The channel strip test in `tests/inspector_tests.cpp` shows the hidden Pre, Equalizer and Strip sections of an audio
track in Set up Sections, reorders them there, and changes their switches, value fields and choices; it checks that a
wheel gesture on an equalizer band's gain and a drag of a value field are each one undo step, that another client's
changes and undo show again, and that the sections are unavailable on MIDI and VCA tracks.

The Surround Pan test in `tests/inspector_tests.cpp` shows the section of an audio channel on a 5.1 output in Set up
Sections, its miniature with the destination's speakers around the room and the source's handle, the speaker buttons'
solo, mute and disable and Ctrl/Cmd-click soloing alone through `channel.set`, and the section unavailable on a MIDI
track.

The pseudo-mode audit in `tests/inspector_tests.cpp` opens the inspector on a track of every kind: an audio track that
plays into a 5.1 output bus, has two versions and sends to an effect channel, a MIDI track, a layered instrument, and
the chord, arranger and signature tracks. It shows every section in Set up Sections, expands each one, and checks that
no visible text, tooltip, drop-down list's fixed entry or menu item is untranslated: the sections and their rows, the
channel strip's bands and dynamics with their tooltips, the sends' rows, the note expression list, the quick controls,
the arranger's lists, and the menus for the sends, the expression functions, retrospective recording and the quick
controls. The audio track's Chords section shows, since the project has a chord track, and lists the two modes that an
audio track follows in, Off and Single Voice (reference manual p. 1340), the MIDI track's the whole list.

A second test checks the lists the inspector builds again as the project changes, which come after the document's own
localize pass: the arranger's events and chain, the signature events, a layer's Delete, and the quick controls' Presets
and targets menus. Each one's tooltip or menu item has text from the table, which in pseudo mode means it is translated
and not empty.
