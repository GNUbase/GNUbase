# Track list

The project window's track list and its track controls (#81, reference manual pp. 66–67, 189–196, 213–219, 225): a
row per track beside the event display's lanes, with the track's name and controls, track selection, renaming,
reordering, heights, folding, duplicating, disabling and removing tracks, and the track controls settings dialog. The
divider beside the event display sizes the track list, and the track name and controls area widths size its rows
(#493).
In the engine: mute and solo, disabled tracks, `track.duplicate` and the track heights and folded folders saved with
the project (#491).

## In the engine

- **Mute and solo** are the channel's switches `mute` and `solo` (`channel.set`, every channel type; solo defeat,
  exclusive solo and listen are in [solo-mute-listen.md](solo-mute-listen.md)). A muted channel is silent. While any
  channel is soloed, only the soloed channels are heard, with the channels they play through (their groups and folders'
  group channels, a MIDI track's instrument) and the channels that play into them (the tracks of a soloed group, the
  MIDI tracks of a soloed instrument track); a muted channel stays silent, soloed or not. A mute automation lane that
  reads and has points overrides the mute button while it plays, also in its gaps where the button's state plays
  ([automation.md](automation.md)). The render snapshot marks the others `silent` (`markSilent` in
  `src/engine/document/rendersnapshot.cpp`), and each silent channel's strip (`ChannelStrip`) glides its output to
  silence over one audio block, and back, so switching doesn't click; the mute button mutes through the fader's mute
  instead, gliding over 5 ms like mute automation, so that switching between the two is seamless. A soloed-out or
  disabled MIDI track's notes and controllers are left out of the snapshot, as a muted part's are, so they don't reach
  its instrument. In the block in which it goes silent, its strip ends the notes and releases the pedals it holds on its
  instrument or MIDI output port, as a mute does, and drops what still comes (`ChannelState::midiSilenced`), and
  so do the strips of its MIDI sends to ports and to other instrument tracks ([midi-effects.md](midi-effects.md)); heard
  again, the chase below sets the pedals to where its parts have them by then, or, if playback neither moved nor ran,
  the strip presses them again. A muted MIDI track's play into its strip, whose mute drops them, and so do the events of the MIDI
  input it monitors: the reference manual (p. 466) only says that mute silences a channel, and a muted audio track
  doesn't pass its input either. Its mute ends the notes that sound and releases the pedals that hold notes, and
  unmuting sends the latest controllers, programs and pitch bends that the mute dropped, after the channel's values that
  the automation sends again at that sample, and sets the pedals back to their values, as a locate chases them
  ([automation.md](automation.md)). Whenever a start, a locate or a cycle jump lands where its mute button or its mute
  lane mutes it, its instrument doesn't chase its controller events, and its strip keeps the track's own chase for
  unmuting; an event of it at the landing position doesn't keep other tracks' kinds from being chased. Like a muted
  audio track's events, a muted MIDI track's notes count for the project's end and where an export starts, and render in
  place and freeze span those of a routed one (`spanOf` in `src/engine/document/renderinplace.cpp`). A silent MIDI track
  doesn't send its controller, pitch bend and channel pressure automation, its MIDI volume and pan (CC 7 and CC 10) and
  its program either: its automation is marked `silent` (`channelAutomation` in `src/engine/audio/automation.cpp`) and
  `AutomationPlayer` plays none of its MIDI lanes, so a muted or disabled MIDI track doesn't change the instrument that
  other tracks play. A MIDI track that one change unmutes (or enables, or solos) and moves to another destination is
  heard again, chase included, on the new destination: its new automation and the new sequences play from the first
  block of the new graph on, and a block of the graph from before keeps playing what it had
  ([architecture.md](../architecture.md), "Audio processing"). Once it is heard again, its automation curves send their
  values at once, but its MIDI volume, pan and program only what changed while it was silent (a new program with the
  MIDI volume and pan after it), so a program change or CC 7 a part played before it went silent stays; if playback
  started, located, jumped or stopped somewhere else meanwhile, or ran while it was soloed out or disabled, or the
  instrument changed, it sends them all, as a jump does. A stop where playback ended moves nothing, as for the
  sequencer: the values stay as playback left them, also those its parts played. A value changed and changed back while
  it was silent, e.g. by undo, didn't change: the player compares with the lanes of the automation that the audio thread
  played last while the track was heard, and with those of the automation it plays now and the newest, which it may
  still hear before the new one (`AutomationPlayer::setAutomation`), so a value changed and muted before any block
  played the change, then set back, doesn't go out either. A soloed-out or disabled track's parts weren't in the
  snapshot when playback moved or ran, so once it is heard again they are chased as the jump would have with the chase
  settings: in that block its automation raises `AutomationPlayer::heardAgain`, and the sequencer that chases the track
  at jumps (`MidiSequencer`: its instrument's, or its own if it isn't routed to one) sends, after the channel's values,
  the latest controller event of each kind before the position (stopped: up to and including the cursor) where that is
  the track's, or where it is of a kind the channel's program, MIDI volume, pan or MIDI automation has just sent,
  whichever track it is on. A later event of another track on the instrument keeps its value: one the channel didn't
  touch isn't sent again, one it overrode comes back. A bank select (CC 0 or CC 32) chased that way brings its MIDI
  channel's latest program if that comes after it, or after the earlier of the two when both are chased, whichever track
  has it, as a jump sends them. After a move while only its mute button muted it, its parts played into the mute: the
  sequencer chases only the kinds the channel sent, whichever track has the latest, and the strip sends the rest of what
  the mute dropped. A later jump while only its button mutes it goes back to those kinds, where a stop keeps the full
  chase of a soloed-out or disabled track. A routed track's own sequencer chases it into its strip in that block too
  (`MidiSequencer::stripChase`, with the same kinds), so the strip learns the pedals that the instrument's chase presses
  and, before it sends what waits, forgets what the mute kept of every kind of that chase and of the kinds the channel
  sent, so each goes out once, with the chased value. A track that isn't routed to an instrument has its own sequencer
  chase it into its events, after the channel's values: before it sends what waits, its strip forgets what the mute kept
  of the kinds of its events at the block's start, but for the kinds of the values the channel sent again there, over
  which what the mute kept wins. A disabled instrument track's parts aren't in the snapshot either: heard again after
  playback moved or ran while it was soloed out or disabled, its own sequencer chases them the same way (a soloed-out
  one's played, and their latest values go out again: the reference manual, p. 1610, chases when soloing too). Notes
  that started while it was silent aren't chased, also with `midi.chaseNotes` on: being heard again isn't a jump, after
  which the instrument has no notes left, and like a mute lane that unmutes in the middle of a note it plays the notes
  that start from there on, not those that sound there. Silent channels don't monitor their input directly either.
- **Disabled tracks** (p. 219): `track.set` `enabled` false disables an audio, instrument or MIDI track. It keeps its
  events, parts and channel settings, but the snapshot leaves its events and parts out (no disk streaming) and its
  channel is silent. Other track types refuse it.
- **`track.duplicate`** (p. 219) copies a track below itself, with its channel and every setting, its audio events
  (on the same clips, crossfades between copies kept), its MIDI parts (notes and controllers with new ids; shared
  copies stay shared copies of the same group), its markers and its automation lanes and points. A folder comes with
  the tracks inside it, whose channels play through the copies of the group channels they played through. It
  announces each copy (`track.added`, `audioEvent.added` and so on) and returns the copy of the track; a marker track
  beyond the project's ten is refused.
- **Track heights and folded folders** (pp. 217, 225, #491): `trackLayout.get` and `trackLayout.set`
  (`src/engine/document/trackvisibility.cpp`) keep `Project::trackLayout`: `heights`, each track's height in dp before
  vertical zoom (20 to 400), by track, and by bus for the rows of busses ([automation-tracks.md](automation-tracks.md)),
  `laneHeights`, those that lanes have of their own, by track and lane (p. 227, #3371, [comping.md](comping.md)), left
  out while there are none, and `folded`, the folded folder tracks. `heights` and `laneHeights` set the given tracks'
  and lanes' and leave the others; `folded` replaces the folded folders among the tracks that are there and keeps the
  fold states of removed tracks, and refuses tracks that aren't folders. Like the track visibility they are settings, not undo steps, and saved with the project in GNUbase's
  extra entry (`trackLayout` in `project.get`), empty for files from before; tracks that are gone are left out of what
  `trackLayout.get` returns, though the project keeps their heights and fold states for undo, which a set of heights and
  a set of folded folders both keep, so undo and redo emit `trackLayout.changed` too when a track with a height or a
  fold state comes back or goes (#1131, #1258). Every change emits `trackLayout.changed`, also when a track with a
  height or fold state is removed (#1258); a set that gives the layout the project has changes nothing: no event, the
  project's revision stays and it doesn't count as modified (`CommandContext::markUnchanged`). A height that isn't a
  number (a NaN from an in-process client) is refused like one out of range: every number in a command's schema must be
  finite, bounded or not (#1258). A file's heights are brought into the range, its heights of tracks that aren't in the
  project (the ones that were removed when it was saved) and its folded tracks that aren't folders are left out, as are
  heights that aren't finite (#991, #1131).
- **DAWproject:** a channel's mute is its `Mute` parameter, solo its `solo` attribute, and a disabled track has
  `loaded="false"`; all three come back from `project.xml` without GNUbase's entry.

## The track list

`ui::TrackList` (`src/ui/tracklist.h`) fills `#track-list` in the project window's main zone, left of the event
display (`resources/ui/project.rml`, `AppUi::showProject`). Like the event display it is one more client of the
engine: it shows the project the event display last read (`EventDisplay::project`, one `project.get` for both) and
sends engine commands, so whatever another client changes shows at once.

```
#track-list                       the element the document gives it, with the context menu #track-list-menu
  .track-list-header              the global track controls: #add-track, #track-controls-settings (document),
                                  #track-type-filter and #track-visibility-agents (icon-only, with their tooltips;
                                  track-visibility.md) and #visible-track-count, the tracks the list shows
  .track-rows                     clips the rows, under the overview line and ruler's height
    listview.tracks[multiple]     the list view (widgets.md), scrolled with the event display
      listitem[value=<id>][level][type]   a tree row per track; .selected, .disabled, .renaming, .versions,
                                          .in-place while the track's in-place editor is open
        .tree-indent, .tree-toggle        from the list view, by level
        .track-color                      the track's color strip, attribute color only with a color (colors.md)
        .track-picture                    the track's picture square, shown with Show Track Pictures while the row
                                          is at least two rows high (picture-room); double-click opens the browser
        .track-name, input.track-name-field   .track-version in the name while ui.showVersionName
        .track-versions-toggle            .versions rows: the arrow that opens the Track Versions pop-up menu
                                          #track-versions-menu (track-versions.md)
        .track-controls > button.toggle[control]   .checked while on, disabled without anything to do
        .track-controls > select.midi-channel[control=midiChannel]   MIDI tracks: value any or 0-15
        .track-controls > select.program[control=program]   MIDI tracks: value off or program:bank (midi-devices.md);
                                          instrument tracks: value none or a program's name, with an external
                                          instrument off or program:bank (external-hardware.md)
        .track-controls > select.instrument[control=instrument]   instrument tracks: value an instrument's id or empty
        button.in-place-toolbar-toggle    MIDI and instrument rows, shown while .in-place: the in-place editor's
                                          toolbar triangle (in-place-editor.md)
        .track-keyboard               .in-place rows: the host of the in-place editor's keyboard, at the row's right
                                          edge (p. 1259); the editor fills it (in-place-editor.md), and the row's
                                          right padding keeps the name and controls clear of it
        .track-lane-headers           .in-place rows: under the keyboard, the host of the editor's controller lane
                                          headers, one per lane at its lane's height (in-place-editor.md)
    .drop-line                    where dragged tracks go, .shown while dragging
```

While a track's in-place editor is open, its row also hosts the editor's keyboard at its right edge, beside the event
display: the editor fills the `.track-keyboard` with the piano keyboard and takes its presses, which are not the row's
to select, move or size the track ([in-place-editor.md](in-place-editor.md)).

- **Width.** The track list starts 280 dp wide (`size` in `project.rml`). Dragging the divider between it and the
  event display (`splitter for="trackList"`) sizes it, between its minimum of 120 dp and what leaves the event display
  its own 72 dp; the event display takes the rest of the main zone. Both minimums and the divider fill the 200 dp that
  the zones' column keeps when side zones take the rest of the window. The docking system keeps the width in the user
  setting `ui.layout` (`windows.project.sizes.trackList`, [docking.md](docking.md)), so it comes back after a restart,
  and any client changes it with `settings.set`. A double click on the divider leaves it alone. A window too narrow for
  both takes the room from the track list once the event display is at its minimum.
- **Name and controls widths** (p. 191). The user setting `ui.trackWidths` has the track name's width for every track
  type (`name`, 20 to 400 dp) and each type's controls area width (`controls`, 0 to 800 dp). Defaults are 120 dp,
  including the transpose track, except marker and ruler controls at 140 dp, tempo at 168 dp so its four controls fit
  on one line, and chord and arranger at 160 dp ([arranger.md](arranger.md)). A missing width uses the setting's default
  for that type, in both the track list and its settings dialog (#857). Widths outside the limits, such as those a later
  GNUbase widened them to, are held at the limits when the settings file is read. The name and controls area are as wide
  as that, and controls go onto more lines when they don't fit, as many as the track's height shows. A track type with
  no controls shown has a controls area 0 dp wide, so its name keeps the room. In a row too narrow for both, such as
  deep in folders or in a narrow track list, the name gives way; what still doesn't fit is hidden at the row's right.
  The dialog keeps what the setting has that it doesn't know, such as another type's width from a later GNUbase.
  `output` (60 to 400 dp, default 142) is the MIDI tracks' Output Group and Channel Width (p. 191), global like the
  name's. With the `output` and `midiChannel` controls next to each other, the row puts them in a
  `span.output-group`, which has that width; the style sheet gives the channel control its own width and the output
  control, which flexes, the rest. Apart, or with only one of them shown, the `output` control has the width alone
  and the channel control keeps its style sheet's. The settings dialog's `#output-width` has it.
- **Track pictures** (pp. 194-196, 467, [mixer-window.md](mixer-window.md)). The user setting `ui.showTrackPictures`
  (Show Track Pictures in the track list's context menu, `track.showTrackPictures`, checked while on) shows a square
  (`.track-picture`) at the lower left of audio, instrument, MIDI, effect and group tracks, and folders with a group
  channel, while the track is at least two rows high (`picture-room`, compare `trackHeight` with `g_trackRow` twice).
  A double click on the square opens the Track Pictures Browser for that track in the project window; the square shows
  the track's picture and its `pictureSettings` with `showTrackPicture` (`src/ui/trackpicture.cpp`), and the list gets
  `.pictures-shown` while the pictures show. The pictures' browser itself is in [mixer-window.md](mixer-window.md).
- **Track colors** (#1314). Code gives a track's `.track-color` strip its color as `background-color` and, only
  while the track has one, the attribute `color`; the themes do the rest. An Alt-click on the row left of the name
  opens the Choose Track Color pane for the track ([colors.md](colors.md)). The themes
  draw the strip as a short 4 dp bar at the row's left (#3365), tint a folder's row in its
  color and light the selected row in its track's color with an outline in it: the strip stretches across the row, and
  a nine-patch skin in the row's color (`track-row-folder`, `track-row-selected`, and `track-row-folder-hover` and
  `track-row-selected-hover` under the mouse) lets the color through. A selected folder row takes the selected row's
  skin. The strip is positioned, so it paints over the row's background; the name, its field, the versions arrow and the
  controls are positioned too and come after it, so they paint over it, and the folder's toggle, which comes before it,
  is lifted with `z-index: 0.5`, below the `z-index: 1` RmlUi gives the controls' select boxes, so an open drop-down
  list lies above the toggle. No row is a stacking context of its own: one would keep a drop-down list in the controls
  under the rows below it. A track without a color keeps the theme's selection. Names are medium
  weight, the row buttons are compact at 20 × 18 dp, and Record Enable's icon is in the record color while it is off, on
  audio tracks and on the chord track's Record Enable too.
- **Rows and lanes.** The event display has a lane per track that isn't hidden, each as high as its track
  (`EventDisplay::trackHeight`, `g_trackHeight` (40 dp) until set, 20 to 400 dp, times vertical zoom), and tells the
  track list when its lanes or view change (`onLayout`). The list sets each row's height from its lane and moves the
  list view up by the display's vertical scroll, so rows and lanes stay level; the header is as high as the overview
  line and the ruler, by style sheet, also without the overview line. The wheel over the list scrolls the display.
- **Controls** (pp. 191–195). The user setting `ui.trackControls` chooses each track type's controls and their order:
  `mute` (M) and `solo` (S), which tracks with a channel always show, `record` and `monitor` (audio tracks), `read`
  (every automation lane of the track reads, or with a click none does; disabled without lanes), `trim` (Trim
  Automation, T, not shown by default: `track.set`'s `trimAutomation`, `.checked` while enabled, left out of tracks
  without a channel (folders without a group channel, video tracks), as Read and Write are; a click sends `track.set` to
  switch it; [automation.md](automation.md)), `write` (Write Automation, W: `track.set`'s `writeAutomation`, `.checked`
  while enabled, `.writing` while a write pass runs on one of the track's lanes, as `automation.writing` announces, and
  `.writing-plugin` too while all of those lanes are plugin parameters; the themes show enabled in the record color,
  writing in the mute's and plugin parameters' writing inverted, p. 871; a click while it writes is the punch out,
  `automation.punchOut` of the track, which leaves it enabled, pp. 872, 885; `track.set` turns reading on for the
  track's existing lanes when enabling it, p. 871, in the same undo step; [automation.md](automation.md)), `timeBase`
  (musical or linear, `.checked` when linear) and on MIDI tracks `midiChannel` (MIDI Channel, p. 349), a drop-down list
  of Any and 1 to 16 that sends `channel.set` `midiChannel` as the inspector's does ([mixer.md](mixer.md)), `output`
  (Output Routing, pp. 349, 1113), a chooser of instruments, visible connected MIDI output ports and installed devices
  ([midi-output.md](midi-output.md)), `program` (Programs, p. 195), the inspector's program selector
  ([midi-devices.md](midi-devices.md)), on instrument tracks `program` (Programs, p. 194) with No Program and the
  programs of the track's instrument by name, as `processor.list` lists them, which `instrument.loadProgram` loads
  ([parameters.md](parameters.md)), or with an external instrument Off and the patches of its MIDI device, which
  `channel.set` `program` and `bank` choose ([external-hardware.md](external-hardware.md)), `editInstrument`
  (Edit Instrument, p. 194), which opens the instrument's panel as the instrument rack's button does
  ([instrument-rack.md](instrument-rack.md)) and is disabled without an instrument,
  and `instrument` (Instrument, p. 194), a chooser of No Instrument and the instruments of the active collection that
  the rack's selector offers (`ui::InstrumentChoices`), with the loaded one even if they don't have it, which sends
  `channel.set` `instrument`; a frozen track has Instrument and Programs disabled; and on MIDI and instrument tracks
  `editInPlace` (Edit In-Place, p. 194), which opens and closes the track's in-place editor with `editor.inPlace` and is
  `.checked` once it is open ([in-place-editor.md](in-place-editor.md)), and on audio, group and effect tracks
  `channelConfiguration` (Channel Configuration, p. 209), which shows the channel's count and sends
  `channel.switchMonoStereo`, disabled on formats other than mono and stereo
  ([multichannel-tracks.md](multichannel-tracks.md)). A click sends `channel.set`, `automationLane.set` in one
  transaction, or `track.set`. A switch's click, and that of an automation lane's Read, goes from what its button shows
  and shows what it sends at once (`.checked`, solo's `.defeated`), as the inspector's toggles do, and doesn't wait for
  the project read after the command (#1852): the rows keep the button as clicked until a read handed on after the
  command's answer is in, so a read from before it doesn't take the click back, and a second quick click switches back.
  That read shows what the engine made of it, such as the other channels' solo after an exclusive solo; a refused
  command, which no read follows, shows the engine's state again at once. Another project (`project.reset`) drops the
  clicks. A click on a row's buttons (`keepselection`, [widgets.md](widgets.md)) leaves the track selection as it is, so
  that the frame that shows it doesn't also lay out the inspector for another track, except on Solo while the user
  setting `ui.selectOnSolo` (Select Channel/Track on Solo, p. 1600, off by default) is on, which selects the track as a
  click on its row does. Folders show Group Editing (`groupEditing`, [folder-tracks.md](folder-tracks.md)), and those
  without a group channel nothing else; the signature track shows Lock (`signatureLock`, `track.set` `lock`) and
  Signature Track Options (`signatureOptions`, [signature-track.md](signature-track.md)), a fixed set (p. 189) that the
  track controls settings dialog doesn't list and keeps as `ui.trackControls` has it. The tempo track's controls are
  `tempoTrack`, Activate Tempo Track (`project.set` `tempoTrackActive`), `tempoLock`, Lock (`track.set` `lock`),
  `currentTempo`, Current Tempo, a text field with the tempo at the project cursor, following it during playback, that
  takes a tempo typed with Enter, `tempoType`, Type of New Tempo Points, a drop-down list for `editing.tempoType`, and
  `tempoLowerLimit` and `tempoUpperLimit`, Visible Tempo Lower and Upper Limit (`tempo.setLimits`,
  [tempo-track.md](tempo-track.md)); ruler tracks have `timeFormat`, `timeOffsetOn`, `timeOffset` and `setTimeOffset`
  ([ruler-tracks.md](ruler-tracks.md)), video tracks `mute`, `lock`, `showThumbnails` (Show Thumbnails) and
  `showFrameNumbers` (Show Frame Numbers, p. 166, [video.md](video.md)), and marker tracks `addPositionMarker`,
  `addCycleMarker`, `activateMarkerTrack`, `markerLocate`, `markerCycle` and `markerZoom` ([markers.md](markers.md)).
  The defaults: mute, solo, record, monitor, read, write and Show Lanes on audio tracks; the same and latency
  compensation on instrument and MIDI tracks, with Edit Instrument on instrument tracks; mute, solo, read and write on
  group and effect tracks; mute, solo, read and group editing on folder tracks (one with a group channel can add write
  and trim); all but the visible tempo limits on the tempo track; all four on ruler tracks; all six on marker
  tracks; mute, lock, showThumbnails and showFrameNumbers on video tracks. A track a freeze locks has Record Enable and
  Monitor disabled, also a MIDI track that plays into a frozen instrument track (p. 220,
  [render-in-place.md](render-in-place.md)).
- **Lock** (pp. 171-180, 192). `lock` protects the events of audio, instrument and MIDI tracks from editing, and shows on
  group and effect tracks too: a click sends `track.set` `lock`, `.checked` while on. The track controls settings dialog
  offers it; it isn't a default ([track-lock.md](track-lock.md)).
- **Latency compensation** (p. 193). `latencyCompensation` is the ASIO Latency Compensation switch of MIDI and
  instrument tracks (`channel.set`'s `latencyCompensation`, `.checked` while on, `disabled` on tracks where it does not
  apply): a click sends `channel.set` as the other switches do, and the track controls settings dialog offers it for
  MIDI and instrument tracks, where it is among their default controls ([midi-recording.md](midi-recording.md)).
- **Show Lanes** (p. 226). `showLanes` shows the lanes of an audio, instrument or MIDI track below it, with their headers
  and Solo buttons, `.checked` while they show: view state, as in the context menu ([comping.md](comping.md)).
- **Volume and Pan** (pp. 192–193). `volume` and `pan` are track controls of tracks with a channel: audio, instrument,
  group, effect and folder tracks with a group channel use `channel.set` `volume` (dB, from silence at the slider's left
  end to the project's `maxVolume` on the right on the volume scale of [widgets.md](widgets.md), 0.1 dB steps) and `pan` (-1 to 1, 0.01 steps); MIDI tracks use
  `midiVolume` (0 to 127, 127 while none is set) and `midiPan` (0 to 127, 64 while none is set). The rows show the
  sliders `slider[control=volume]` and `slider[control=pan]`, compact and side by side
  (`resources/styles/tracklist.rcss`), and follow `channel.changed` directly, so a drag's latest value shows without a
  project read (#1881). A drag, wheel turn or held arrow key sends one `history.transaction` per gesture
  (`EngineBinding::sendStep`, description "Change Volume" or "Change Pan"); a refused step shows the engine's value
  again. The track controls settings dialog offers them as Volume and Pan, MIDI Pan on MIDI tracks, for each applicable
  type, and `ui.trackControls`' schema accepts them.
- **Level meters** (pp. 341, 467, #2891). Every track with a channel has a narrow meter at its row's right edge
  (`.track-meter`, `ui::TrackMeters`), a bar per channel for mono and stereo tracks and one with the loudest channel for
  others, on the mixer's +3 dB digital scale with its color handles (`meter.colorHandles`), falling back by
  `meter.fallback`. It shows what the channel's meter measures (`meter.get`), so a monitoring track shows its input
  after its fader. A record-enabled audio track that doesn't monitor, by its button or `audio.autoMonitoring`, shows
  what it records instead: the level of its input's meter, of the channel with each bar's number or the one it takes
  (`inputChannel`). So does a monitoring track with direct monitoring on, as the device plays its input past the
  channel. The clip mark over the bars (`.track-clip`) lights at 0 dBFS and stays until a click on it, which resets all
  channels' maxima as in the mixer (`meter.reset` with `channels`). The meters are read once a frame through the UI's
  one meter reader ([metering.md](metering.md)), only those of the rows in view.
- **Selection** (pp. 218–219) is the list view's: a click selects a track, Ctrl-click adds or removes one,
  Shift-click selects a range, and Shift-click on a selected track deselects it (the list view's `shiftdeselects`,
  [widgets.md](widgets.md)). Up and Down step through the shown tracks, in the list and wherever the project window
  has the focus (`track.selectPrevious`, `track.selectNext`), and scroll the selected track into view; in the list,
  Shift+Up and Shift+Down extend the selection. With several tracks selected, Up selects the track above the topmost
  selected one and Down the one below the bottommost, leaving that track alone selected; at the first or last track
  nothing changes. While an event or part is selected, they also select the first one on the new track, by position
  ([parts-and-events.md](parts-and-events.md)), unless the user setting `ui.upDownSelectsTracksOnly` (Use Up/Down
  Navigation Commands for Selecting Tracks Only, off by default) says they only select tracks. A right click on a
  track that isn't selected selects it for the context menu. The selection is the UI's, not the project's
  (`TrackList::selection`), like the event display's.
- **What the selection follows.**
  - The mixers (p. 1600): while the user setting `ui.syncSelection` (Sync Selection in Project Window and Mixer, on by
    default) is on, the channels selected in the lower zone's mixer and the mixer windows are the selected tracks', both
    ways ([mixer-window.md](mixer-window.md), Selection).
  - Added tracks (#2920): the tracks that the user adds in this window become the selection and scroll into view, opening
    a folded folder they are in: with the add track dialog (all of Count), a double click, a track preset, Import Tracks,
    or audio and MIDI files imported or dropped (all new tracks of one import). `TrackList::selectAdded` waits for the
    project read that has them; a selection made meanwhile wins. The dialogs call it with
    `gnubase.ui.selectAddedTracks`. An effect track added for a send leaves the selection on the channel whose send it
    is, so that the inspector and the channel settings window stay with it. Tracks that MCP, Lua or another client adds, and those undo and redo bring back,
    leave the selection alone.
  - Events (p. 1596): while the user setting `ui.trackSelectionFollowsEvents` (Track Selection Follows Event Selection,
    off by default) is on, selecting events or parts in the project window selects their tracks, also a click on one
    that is already selected. Events just made (a double click, a copy, Paste) are selected before the project read that
    has them: the tracks follow with that read, unless tracks are selected meanwhile. The event selection
    never follows from this, and deselecting the events keeps the tracks.
- **Renaming** (p. 214): a double click on a name, or `track.rename` (Alt+F2) for the first selected track, shows a
  text field with the name selected; Enter or leaving it sends `track.set` `name`, Escape keeps the name.
- **Adding tracks** (p. 198): a double click in the empty part of the list, below the last track, adds a track like
  the selected one below it, or a MIDI track ([add-track.md](add-track.md#double-click)).
- **Moving** (pp. 213–214): dragging a row moves the selected tracks (or the dragged one, if it isn't selected) to
  where the line shows: before the track in the upper half of a row, after it in the lower half, and into a folder,
  last, on the middle of the folder's row. The moves are `track.move` commands in one `history.transaction`, "Move
  Tracks", so one undo restores the order.
- **Heights** (p. 217): the mouse over a row's lower edge (its last 4 dp), or an automation track's, shows the vertical
  resize cursor ([pointers.md](pointers.md), #3167), and dragging it sets its track's height, with Ctrl (Cmd) every
  track's: all the tracks of the project, as the manual says, also those inside folded folders and those the track
  visibility hides (#1131). Releasing the mouse sends the heights the drag changed with `trackLayout.set`, and nothing
  for a press that changed none or a drag that ends at the heights the engine has (also at the limit of 20 or 400 dp). A
  drag under way keeps the heights it gave its tracks through `trackLayout.changed`, but takes the other tracks'
  heights, also from a failed set's `trackLayout.get` that arrives during the drag, and its release compares with the
  engine's heights, also those that came during the drag. A drag whose release never reached the list's document ends
  when the list learns that the button is up (RmlUi clears `:active`): on the next move, also over the event display, it
  sends the heights it changed, and a press on the list still ends one whose button up wasn't heard. `project.reset`
  ends it without sending anything. Heights are the project's, saved with it, but not in its undo history. Lanes are
  sized the same way by their headers ([comping.md](comping.md)).
- **Folding** (p. 225): a folder's toggle, or Right and Left on the selected folder, folds and unfolds it; the tracks
  inside a folded folder leave the list and the event display (`EventDisplay::setHiddenTracks`) and still play.
  Project > Track Folding: Toggle Selected Track, Fold Tracks, Unfold Tracks and Flip Fold States
  (`track.toggleFolding`, `track.foldAll`, `track.unfoldAll`, `track.flipFolding`). Each sends the folded folders
  with one `trackLayout.set` when they changed: they are the project's, like the heights, and every set that changes
  something advances the project's revision, which makes it count as modified (#991). A set that fails, such as one
  that names a track another client removed before the list heard of it, changes nothing in the project, and the list
  reads `trackLayout.get` again and shows what the project has (#1131). While a set of its own is on its way, the list
  keeps its folders as they are: an event from before that set would take the later change back (#3191). The list also hears of the fold states that
  undo and redo bring back with a track (`trackLayout.changed`, #1131).
- **Another project** (#491): the list follows `trackLayout.changed` and, on `project.reset` (`project.new`,
  `project.load`), takes the new project's heights and folded folders from `trackLayout.get` and drops the old ones,
  and the selection: the new project's tracks can have the old ones' ids.
- **Track handling** (pp. 213, 219): Project > Remove Selected Tracks, Remove Empty Tracks, Duplicate Tracks, and in
  the context menu also Disable and Enable Selected Tracks (`track.removeSelected`, `track.removeEmpty`,
  `track.duplicateSelected`, `track.disableSelected`, `track.enableSelected`) and Set Record Folder
  (`track.setRecordFolderSelected`, for the selected audio tracks, [recording.md](recording.md)), each one undo step: Remove Empty
  Tracks is the engine command `track.removeEmpty` (#630), which the menus and key commands run like any engine
  command, the others are UI commands that send a `history.transaction`.
  The engine finds the empty tracks in its current project, so a Lua script or MCP client gets the same result without
  the UI, and the list's copy of the project, which can be behind a change from another client, doesn't decide. Empty
  tracks are audio, instrument, MIDI and marker tracks without events, parts, markers or automation, and folders
  without tracks, unless another track's channel outputs or sends to theirs; group and effect tracks are where others
  play through, VCA tracks control channels, and ruler, tempo and signature tracks hold no events: they stay. What it
  removes can leave other tracks empty, such as an instrument track that only empty MIDI tracks played or a folder
  (with its group channel, nested or not) that held only empty tracks, so it looks again until nothing more goes: one
  run leaves no empty tracks, in one undo step, and none if nothing is empty. It removes a folder with one
  `track.remove`, which takes the tracks inside along, and returns every track removed. Plugins in a channel's slots
  and an instrument track's instrument don't keep a track. After all removals it announces the final active marker
  track once, only if it changed, so clients never hear of a passing activation (#983).
- **Group Track and Effect Track to Selected Tracks** (pp. 546, 554): the context menu's commands
  `track.addGroupToSelected` and `track.addEffectToSelected` open the add track dialog for a group or effect track
  that the selected tracks play or send into ([add-track.md](add-track.md), [routing.md](routing.md)), and VCA Track
  to Selected Tracks (p. 517), `track.addVcaToSelected`, for a VCA track that controls them
  ([link-groups.md](link-groups.md)). Remove Selected Tracks asks first when a track it removes holds something
  (`resources/ui/remove-tracks.rml`): the list decides from its copy of the project, by content alone, so a track with
  events, parts, markers or automation, or a folder with such a track inside, warns, whatever plays into it. Remove
  removes them, Cancel or Escape keeps them, and Remove with "Don't show this warning again" checked also turns the
  user setting `ui.removeTracksWarning` (Display Warning before Deleting Non-Empty Tracks, on by default) off when
  Remove is chosen, which any client can turn on again with `settings.set`; Cancel leaves it on. A track that another
  client removes while the dialog is open is skipped, and the rest still goes; when none are left no step is made,
  and while the dialog is open Remove Selected Tracks only brings the project window to the front, when it is run in
  another window. Its `history.transaction` announces the final
  active marker track once after all commands, only if it changed, regardless of the order in which a client removes
  the tracks (#983).
- **Track presets** (pp. 199, 238-243): the context menu's Add Track from Preset, Save Track Preset and Load Track
  Preset open the track preset dialog for the selected tracks ([track-presets.md](track-presets.md)).
- **Freeze and render in place** (pp. 219-220, 992, 1471-1477): the context menu's Freeze/Unfreeze Selected Tracks
  (`track.freezeSelectedSettings`) opens Freeze Channel Options for the selected audio and instrument tracks that
  aren't frozen and freezes them, or opens Unfreeze Channel Options when every one is frozen; a frozen track's row has
  `.frozen`, which the themes show like a disabled one, and its Record Enable and Monitor buttons are disabled, as those
  of a MIDI track that plays into a frozen instrument track are ([render-in-place.md](render-in-place.md)). Edit >
  Render in Place > Render (with Current Settings) (`track.renderSelected`) renders them in place, or the selected
  events and parts or the selection range ([render-in-place.md](render-in-place.md)).
- **Key commands.** `AppUi` adds the track list's commands (`TrackList::actions`) as key commands in the project
  window's focus zone, enabled while the list exists and, for those of selected tracks, while tracks are selected,
  so the menus disable them otherwise.

- **Track visibility** (#166): the tracks the Visibility tab hides leave the list and the event display
  ([track-visibility.md](track-visibility.md)).
- **Automation tracks** (#121) have rows below their track's own, which reaches down over them; Show/Hide
  Automation is in the lower left corner of each track with a channel ([automation-tracks.md](automation-tracks.md)).

## Track controls settings

`resources/ui/track-controls.rml` (pp. 189–191), opened by `#track-controls-settings`, the context menu or the UI
command `track.controlsSettings`: the track types with controls on the left (audio, instrument, MIDI, group, effect,
folder and tempo), the hidden and the visible controls of the selected type, Add, Remove (not for mute and solo), Move
Up, Move Down and Reset (the type's controls and controls area width, from `settings.list`), and below them Controls
Area Width (`#controls-area-width`, the selected type's) and Track Name Width (`#track-name-width`, global), held at the
setting's limits. Ctrl-click on a width field sets its default from `settings.list`. OK saves every type with
`settings.set` `ui.trackControls`, `ui.trackControlGroups` and `ui.trackWidths`, which the track list follows; Cancel
and Escape drop the changes.

- **Group and Ungroup** (p. 190). The visible list takes several rows (Ctrl-click, Shift-click). Group makes the
  selected controls, which must be next to each other, a group, together with the groups they are in; each group shows
  its number at the right of its rows. Ungroup with a group's first (topmost) control selected dissolves the whole
  group; with another member selected it takes only that control out of the group (p. 191), and what is left stays a
  group while two or more of its controls are next to each other. Move Up and Move Down move a group as a whole and
  move a control past a whole group; removing a control takes it out of its group, and a group of fewer than two
  controls is none. The groups are the user setting `ui.trackControlGroups`, by track type:
  lists of controls that are next to each other in `ui.trackControls`; Reset takes the type's groups away. The track
  list keeps a group's controls together: a row puts the controls of a group that are next to each other in a
  `span.control-group` (`display: flex` without wrap), so that when the controls area wraps its controls onto more lines
  a group moves to the next line as a whole. A group member that isn't shown, or isn't next to the others, is no part
  of it, and a group of one control is none.
- **Controls Area Preview** (p. 191). `#controls-preview` shows the selected type's visible controls as the track
  list draws them (M, S, icons and drop-downs: the Lua function `ui.trackControlRml` gives the track list's RML,
  styled by the same `.track-list .track-controls` rules), only to look at, a group's in one unit, in a frame (the
  `display` skin) as wide as the controls area width: it shows which controls fit the width and where they wrap, and
  follows the field, the lists and the type.
- **Presets** (p. 191). The row of `#controls-preset` (the list), `#controls-preset-name`, Save and Delete keeps
  presets in the user setting `ui.trackControlPresets`: each the controls, groups and widths of all the types as the
  dialog shows them, applied or not. Save writes them at once under the name typed, replacing a preset of that name;
  choosing one puts its values into the dialog (only the controls its type has), and OK applies them; Delete takes
  the chosen preset away. The setting's schema takes each preset's members as `ui.trackControls`,
  `ui.trackControlGroups` and `ui.trackWidths` do, so `settings.set` refuses one the dialog couldn't apply. Switch
  Presets (`#switch-track-presets`, in the footer's right corner, a 24 dp strip under the rows that they and the event
  display's lanes end above, so the last track scrolls clear of it) opens `#track-presets-menu` with the presets by
  name, and a click sets `ui.trackControls`, `ui.trackControlGroups` and `ui.trackWidths` to the preset's values for
  the types it names (a width it doesn't have at the default, the groups of a type it names without any are none);
  `#track-preset-name`, in the footer's left corner, shows the name of the first preset the three settings are those of,
  and the menu checks it; after any other change it is empty.
- **Reset All** (p. 191) sets the controls, groups and widths of every type, and the global name and output
  widths, to the defaults.

The dialog's static text, its Lua-built control names and preset entries and the tooltips and shortcut letters of the
controls the track list and the preview draw come from the string table ([localization.md](localization.md))
(`trackControls.*`). `tests/tracklist_tests.cpp` audits the dialog with a saved preset, user preset names marked as user
data and every track type in pseudo mode.

The track list's rows, controls, automation rows, menus, meters, picture squares and the Track Pictures Browser take
their text from the string table ([localization.md](localization.md)): the track, version, preset, marker, chain,
instrument, program, port, device, parameter and picture names stay user data, and the undo step names come from
`undo.*`. `tests/tracklist_tests.cpp` audits them in pseudo mode.

## Not yet

Dividing the track list, track presets, edit channel settings, the programs and presets of instrument
plugins for Programs (#73, #72), the track height presets menu, snap track heights, the preferences dialog's page
for `ui.removeTracksWarning` and `ui.upDownSelectsTracksOnly` (#162). Folders' group channels, data blocks and Move
Selected Tracks to New Folder are in [folder-tracks.md](folder-tracks.md). The mixer's R and W are in
[mixer-window.md](mixer-window.md).

The optional MIDI Output Routing control uses cached port names and the shared project state. An unavailable selected
port or missing device remains listed. A device choice updates Programs to its patches; Not Connected clears the direct
port, instrument and device. With the row selected, Shift+Alt applies a choice to every selected MIDI track in one undo
step, including when reselecting the current port; other track types keep their routing. If the row whose chooser is
used is unselected, Shift+Alt changes only that row, as in the mixer, and keeps the selection. MIDI port and device
events refresh the choices, without adding project reads on level changes. The control is
`select.midi-output[control=output]` inside `.track-controls`, with its dimensions scoped in RCSS.

## Checks

- `tests/trackmeters_ui_tests.cpp`: a signal on the input moves the meter of the record-enabled track with monitoring
  on and off and with direct monitoring, one without signal stays dark; a mono track's bar shows the channel it takes;
  the clip mark stays until clicked; rows out of view have no reading.
- `tests/document_tests.cpp`: which channels mute and solo silence, also through groups and from MIDI tracks to
  instruments, with undo; disabled tracks in the snapshot and which types refuse it; `track.duplicate` with a
  channel, events, automation, MIDI notes, a folder with its routing, undo and the marker track limit.
- `tests/mixer_tests.cpp` renders muted and soloed tracks and the glide; `tests/sequencing_tests.cpp` plays a muted, a
  disabled and a soloed MIDI track into an instrument, that soloing another track or disabling one ends its notes and
  pedals at once, there and on a MIDI output port (`tests/midioutput_tests.cpp`), and checks that muted, soloed-out and disabled ones send it no
  automation (controller, pitch bend and channel pressure), MIDI volume, pan or program, and that one heard again keeps
  its part's program and CC 7 and sends what changed meanwhile, each once, also while the transport stands, nothing for
  values changed back by undo, and after playback started, located or jumped meanwhile (also a cycle jump) the channel's
  values, then its parts' chase, disabled or muted, also stopped at the cursor, but nothing again after a stop where
  playback ended, which isn't a move, not without the chase settings, and with another track's later program change,
  which comes back after the channel's, and CC 1, which isn't sent again, a pedal the chase presses that its mute
  releases, playing and while the transport stands, a track disabled at one move and muted by its button at a later one
  chased in full, the channel's values before what the mute kept after a stop, and a value its MIDI input sent into the
  mute forgotten for the chase, a track that playback ran over while it was disabled, not muted by its button, chased
  once it is heard again, a track heard again when another track's solo ends chased after a move or after playback ran,
  an instrument track enabled after playback moved or ran while it was disabled chasing its parts, a note that another
  track's mute button kept from it ended when a MIDI track leaves its instrument, a cycle jump or a start forgetting
  what the mute dropped before it, a track muted by its button and disabled at a move, enabled first and unmuted later,
  chased once, a track that its button unmutes in the block of a locate or a cycle jump getting the jump's chase once, a
  track muted by its button or a mute lane where playback lands left out of the instrument's chase and its strip sending
  its own when heard again, a mute lane at the landing position leaving the instrument track's chase alone and keeping
  its own track's values for unmuting, also after a cycle jump, and a button-muted track that gets a mute lane left out
  of the chase where the lane mutes; `tests/midi_tests.cpp` chases a track heard again in the sequencer, playing,
  stopped, with its channel's kinds, muted only by its button, with a cycle jump in the same block, without chase
  settings and after a chase that didn't fit, a bank select with another track's program, also between the select's MSB
  and LSB, its LSB alone, a program at the select's position on an earlier or a later track and a track muted by its
  button whose channel has a bank, a routed track's chase into its strip alone, in that block, and beyond a block, each
  event once, a track only its mute button muted chased in full after a chase that didn't fit, and an instrument that
  leaves a track out of its chase in the blocks whose automation its mute button mutes; `tests/automation_tests.cpp`
  has the strip forget what the mute kept of the kinds chased for a track heard again, of a soloed-out track's whole
  chase and of an unrouted track's chase in its events, the player hand the mute button to the instrument's chase with
  the automation it plays, a value changed, muted before a block played it and set back, sending nothing again, and a
  track heard again sending what its mute kept in the block whose automation hears it, also from a strip of the graph
  from before; `tests/transport_tests.cpp` has the jumps that the sequencer, the automation and the mute find;
  `tests/dawproject_tests.cpp` saves and loads mute, solo and disabled tracks, also from `project.xml` alone.
- `tests/tracklayout_tests.cpp`: `trackLayout.set` setting heights and replacing the folded folders, refusing unknown
  tracks, folded tracks that aren't folders and heights out of range or not a number, not an undo step, without tracks
  that are gone, and saved and loaded with the project; a new project starts without; undo and redo announcing the
  layout when a removed folder with a fold state comes back or goes, and a folded set keeping the fold states of removed
  folders for undo; `track.remove` announcing the layout when a removed track has a height or fold state, alone and in a
  transaction; a set that changes nothing leaving the revision and the events alone, and a transaction of only a no-op
  set changing nothing while one with a track command keeps its undo step and revision; `trackLayoutFromJson` with
  heights that aren't finite. `tests/engine_tests.cpp`: a NaN outside every minimum and maximum, and every number that
  isn't finite refused, bounded or not.
- `tests/tracklist_tests.cpp`: Show Track Pictures in the track list's context menu shows the picture squares, checked
  while on and remembered in `ui.showTrackPictures`, hiding them on tracks shorter than two rows; a double click opens
  the Track Pictures Browser, Import adds a PNG to the user library, the User tab's Remove deletes the selected picture,
  Reset Current Picture clears the track's picture and settings, and OK gives the track the picture with its rotation,
  zoom and intensity; the browser has no untranslated text in pseudo mode.
- `tests/tracklist_tests.cpp` drives the app's project window with `ui::Automation`: rows level with the lanes and each
  type's controls; every control's button and the engine's state both ways; Mute, Solo, solo defeat and a lane's Read
  shown at the click while the engine is held, kept against a read from before the clicks, two quick clicks switching
  back, an exclusive solo turning the other's off, and a Mute the engine took kept until its read (#1852); Track Read
  Automation, Switch Time Base on a linear track, Activate Tempo Track, and the transpose and chord tracks' switches
  shown at the click and kept against a read from before them; a refused click keeping a later click of the same switch
  still out; another project dropping pending clicks; an exclusive solo's Ctrl-click on Solo leaving the selection as it
  was; Record Enable and Monitor disabled on frozen tracks and MIDI tracks that play into a frozen instrument track, and
  clicks on them doing nothing; selection with clicks, modifiers, Shift-click deselecting, the arrow keys and the key
  commands; Up, Down and Alt+F2 pressed with the focus in the event display and in the list, selecting the first part on
  the new track or keeping the parts selected on an empty one, Shift+Up in the list, `ui.upDownSelectsTracksOnly`,
  several tracks selected stepping from the topmost or bottommost, and nothing changing at the ends; the warning before
  removing tracks that aren't empty, for a track per kind of content (audio events, audio parts, MIDI parts, markers,
  automation) and folders for the tracks inside, with Cancel, Escape, Remove, one undo step, "Don't show this warning
  again" and `ui.removeTracksWarning` from another client, the warning following another client's removals, "Don't show
  this warning again" checked with Cancel, a second command while the dialog is open doing nothing, and the dialog
  closing when the track list goes away; renaming with Enter and Escape; moving by a drag and undoing it; heights by a
  drag, with Ctrl for all; the wheel; folding from the toggle and the commands, in the event display too; duplicating,
  disabling, enabling and removing from the context menu and the commands; the settings dialog's Add, Remove, Move Up
  and Reset, saved in the user setting and shown in the rows, its Group, Ungroup, preview, Reset All and presets, and
  MIDI Channel and Output Routing offered for MIDI
  tracks alone; Output Routing choosing ports by display name, excluding hidden ports, hot-plugging, devices and their
  patches, unavailable devices, instrument destinations and Not Connected, Shift+Alt routing only the selected MIDI
  tracks as one undo step and reselecting the current port, an unselected row routed alone with no MIDI track selected
  or another MIDI track selected; the divider dragged both ways and to both limits, with the rows, the event display and
  its lanes following, its double click, the width in `ui.layout`, from another client and `Docking::setSize`, a size
  set before its window is attached refused, a size too large for the window, a narrow window, a side zone squeezing the
  main zone, a larger UI scale and the dragged width after a restart; and the track name and each type's controls area
  width from the dialog, its limits, Ctrl-click to the type's default and Reset, from another client and with defaults
  for what the setting leaves out, a transpose track's controls area at 120 dp, the setting's unknown keys kept, the
  controls on more lines in a narrow controls area at any track list width, and the name giving way deep in folders and
  in a narrow track list, and an empty controls area taking no room in a narrow track list; heights, folded folders and
  the selection not taken into a new project's tracks with the same ids, and heights and folded folders back after
  saving and loading the project; sending only the changes, checked in `engine.commandLog` (a press that moved only
  sideways, Unfold Tracks with nothing folded and Fold Tracks with both folded send no `trackLayout.set`); Ctrl setting
  every track's height, also inside folded folders and one the track visibility hides; a drag that ends where it
  started, also after another client gave the track another height meanwhile, and one that stays at the limit sending
  nothing, checked in `engine.commandLog`; a drag whose release never came ending with the next press, and one whose
  release was lost ending when the list learns the button is up, also with the next press in the event display; a failed
  set (a track removed meanwhile, a folded folder removed meanwhile) showing the project's heights and folded folders
  again, and its layout read arriving during the next drag keeping the drag's heights; a folded folder that undo brings
  back being folded in the list, also when the list took the engine's layout meanwhile; Write Automation on a track and
  its automation tracks enabled, writing, writing only plugin parameters, a click while it writes punching out and
  keeping write on, enabling it turning reading on for the track's existing lanes, and Write Automation left out of a
  folder's default controls but addable to a folder with a group channel (#122); and the rows in their
  tracks' colors (the golden image `track-list-rows`), at dp ratios 1 and 2, a row's MIDI Channel list open over the
  rows below it for the mouse, including a folder row's toggle under an open list, the hover skins on colored folder and
  selected rows and a selected folder row's selected skin, the compact row buttons, the strip back
  to a bar when the selected track's color is removed, and the same look in the other themes. A Ctrl-click on the tempo
  track's controls area width resets it to the engine's
  default from `settings.list`, not a copy in the dialog. Trim Automation is opt-in, sends `track.set` `trimAutomation`,
  follows another client's change and is left out of folders without a group channel and of video tracks (#122).
- `tests/tracklist_tests.cpp`: Select Channel/Track on Solo (`ui.selectOnSolo`) selects a track on a click on its S
  while the preference is on, and with it off a click on S leaves the selection as it is; `tests/preferences_tests.cpp`
  checks that it is a preference, off by default.
- `tests/trackselection_ui_tests.cpp`: the track selection and the mixers' channel selection following each other, with
  hidden tracks and channels, busses, the setting off and no project read; tracks added with the dialog, a double click
  and dropped files selected and in view, and not those of another client or a redo; a folded folder opening; and the
  track selection following the selected events only while its setting is on. `tests/trackpresets_tests.cpp`: the track
  added from a preset is selected.
- `tests/inspector_tests.cpp`: Edit Instrument, Instrument and Programs of instrument tracks, in the inspector and the
  track list.
- `tests/settings_tests.cpp`: track widths from a later GNUbase outside the limits are held at the limits when the
  settings file is read, and the held values are written back once the setting changes.
- `tests/tracklist_tests.cpp`: Volume and Pan are offered by the track controls settings dialog for audio and MIDI
  tracks and not for marker tracks; the rows show the channels' values and another client's changes, and a drag edits
  the audio channel's volume and pan and the MIDI channel's midiVolume in one undo step each.
- `tests/tracklist_tests.cpp`: ASIO Latency Compensation is offered by the track controls settings dialog for MIDI and
  instrument tracks and not audio, switches `channel.set`'s `latencyCompensation` both ways, and is disabled where a
  control layout lists it for a track it does not apply to; `tests/preferences_tests.cpp` checks the
  `midi.latencyCompensationDefault` preference and `tests/inspector_tests.cpp` the inspector's button.
