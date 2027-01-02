# Mixer window

The mixer windows and the mixer in the project window's lower zone (#106, reference manual pp. 434–462, 496–498):
the channels of the project side by side, with a toolbar, channel visibility and the channel type filter, the
channels' order, pictures and notes, and in the windows the left zone. The channel strip's pre, equalizer and strip
sections and the panner are in [channel-strip.md](channel-strip.md), the sends in [routing.md](routing.md); the faders'
and panners' engine side is in [mixer.md](mixer.md).

## In the engine

- **What a mixer hides** (`mixer.get`, `mixer.set`). Each mixer has a view of its own: `lower`, the lower zone's, and
  `window1` to `window4`, the windows'. A view has `hidden`, the channels and busses it doesn't show by id, and
  `hiddenTypes`, the channel types its filter hides: `input`, `audio`, `instrument`, `midi`, `group` (folders' group
  channels too), `effect` and `output` (`g_mixerChannelTypes`, `mixerChannelType` in
  `src/engine/document/mixerviews.h`). `mixer.set` changes what it is given and emits `mixer.changed` with the view;
  it refuses ids that are neither a channel nor a bus. `mixer.get` leaves out channels that have gone since. As in the
  reference, the lower zone's mixer and the windows don't follow each other's visibility (p. 442).
- **Zones** (pp. 436-437, 443): a view also has `lockedLeft` and `lockedRight`, the channels and busses the Zones tab
  locked to the left or right of the fader section, by id, sorted and once each, a channel on one side only.
  `mixer.set` changes what it is given; locked channels are always displayed, so `mixer.get` leaves them out of
  `hidden` as well, and leaves out ones that have gone. Like the zoom, they are settings, not undo steps: Undo
  Visibility Change neither counts nor takes them back.
- **Zoom** (p. 448, #542): a view also has the zoom palette's `channelWidth` and `sectionHeight`, steps from 1 (the
  narrowest strips, the lowest sections) to 5 (`g_mixerZoomSteps`), 2 by default, which `mixer.set` changes and
  `mixer.changed` brings like the rest. Its `channelCount` is Set Number of Channels: the strips the fader section
  fits (1 to 64, `g_mixerMaxChannelCount`), in place of the width's step, 0 (the default) for none; `channelWidth`
  given without it sets it to 0. They aren't visibility changes: Undo Visibility Change neither counts nor takes them
  back.
- **Linked windows** (`linked` in `mixer.get` and `mixer.set`, reference manual p. 462): the mixer windows can be
  linked. Linked windows share what they hide, their filter and the fader section's zoom (`hidden`, `hiddenTypes`,
  `channelWidth`, `sectionHeight`, `channelCount`), so a change in one reaches them all, and the UI scrolls them one
  after another: each starts where the previous one's visible channels end, so that together they show all channels
  of the fader section, and scrolling one moves the chain by the same amount. A window that links joins the chain's
  state; the Zones tab's locks stay with each window. The lower zone's mixer is excluded, and `mixer.set` refuses to
  link it. Each linked window records a broadcast change as its own visibility change, so Undo Visibility Change in
  one undoes it in them all. A window that joins takes the chain's history, so undo and redo in any of them act on
  the chain's last change, not on the join.
- Views are settings, like snap: not undo steps (undo takes back a track, not what a mixer hides), saved with the
  project in GNUbase's extra entry (`mixers` in `project.get`), empty for files from before. A `mixer.set`,
  `mixer.showTracksWithData`, `mixer.showConnected`, `mixer.undoVisibility` or `mixer.redoVisibility` that leaves the
  view as it is changes nothing: no event, and the project's revision stays (#1258).
- **Undo and Redo Visibility Change** (p. 457, `mixer.undoVisibility`, `mixer.redoVisibility`): each mixer keeps the
  views before its last 10 visibility changes, `mixer.set` calls that change `hidden` or `hiddenTypes` and
  `mixer.showTracksWithData` or `mixer.showConnected` calls that change `hidden` (`Project::mixerHistory`), and those it undid until the next change. A mixer that follows the track list (below)
  also counts each change the track list makes to its channels as one, so undo takes back exactly the last; channels
  the track list hides again right after a `mixer.set` (a folder's tracks) are part of that set's change. Not kept in
  the file, and a loaded project has none; with nothing to undo or redo, the view stays.
- **The agents that pick channels** (p. 456): `mixer.showTracksWithData` shows only the channels of the tracks with
  events or parts, with `range` `all`, `cursor` (those at the project cursor) or `locators` (those between the left and
  right locators, in either order), and hides the others and the busses. `mixer.showConnected` shows only a channel or
  bus and those connected to it: what its audio or MIDI goes to through outputs, sends and the tracks that record it,
  and on from there, and what comes to it the same ways, so a group shows the tracks that play into it and its output
  bus, but not the effect channels those tracks also send to. Each is a visibility change as `mixer.set` makes one.
- **The Functions menu's channel commands** (pp. 462-463): `mixer.resetChannels` resets the equalizer, the inserts
  and the sends of the given channels and busses (of all of them, without `channels`), with solo and mute off, the
  fader at 0 dB, the pan at the center and the surround panner at its defaults, in one undo step. `mixer.saveChannels` writes the given audio channels'
  fader, pan, strip sections, sends and inserts, but not their routing, to a JSON file of its own
  (`gnubase-mixer-channels`), and `mixer.loadChannels` reads such a file and gives its channels' settings to the given
  channels in the order given, in one undo step, so that they load into any project; a saved send's destination
  resolves by the name it had when saved, since ids are per project; one to a plugin's side-chain input stays while
  that plugin is in its slot.
- **Notes** (p. 497): the channel's notes (`channel.set` `notes`), which the inspector's notepad edits too
  ([inspector.md](inspector.md)). **Pictures** (pp. 194-196, 467, 497): `track.set` `picture`, an image file (PNG,
  JPEG, BMP or SVG) that the mixer and the track list show, or empty; a relative path is taken from the working folder
  and kept absolute. `pictureSettings` (`rotation` 0 to 359 degrees, `zoom` 1 to 8, `offsetX` and `offsetY` -1 to 1 for
  the visible part while zoomed, `intensity` 0 to 100 for the track color applied to the picture) is saved with the
  project, copied by `track.duplicate` and reset when the picture is cleared. Pictures and settings are undo steps;
  notes are saved in DAWproject's `comment` too. Pictures go with the project file as freeze files do, so a project
  keeps them when it moves (the reference keeps them with the project as well, in its folder Track Pictures, p. 125):
  `project.save` embeds each picture under `pictures/` and a load extracts it into the project's media folder, where
  `media.cleanup` leaves it; with `embedMedia` false the file refers to a picture relative to itself when it is in the
  file's folder, otherwise by its absolute path, as it does to a picture that is missing. GNUbase's extra entry has them
  as `pictures`, by track id.
- **Track picture library** (pp. 195-196): `track.pictures` lists the Track Pictures Browser's pictures: `folder`, the
  user library in the user settings' folder (`Track Pictures`), `user`, its pictures, and `factory`, the pictures that
  ship in `resources/track-pictures`, each `{name, file}` sorted by name. `track.importPicture` `{paths}` copies PNG,
  JPEG, BMP or SVG files into the user library under their own names or free ones, refusing a file that isn't such a
  picture, is larger than 8 MiB or can't be read without copying any; `track.removePicture` `{file}` deletes a user
  picture, refusing factory pictures and files outside the library. Both announce `track.picturesChanged` with the
  library.

## The mixer

`ui::Mixer` (`src/ui/mixer.h`) fills an element with the toolbar and the fader section. It reads the project with
`project.get` after every undo step or new project and the view with `mixer.get`, follows `mixer.changed`, and sends
engine commands, so whichever client changes the project or the view, the mixer shows it at once. A step that changed
only channels or busses, such as each step of a fader, panner or knob drag, it reads none for: it takes the channels
and busses that `channel.changed` and `bus.changed` or `bus.volume.changed` bring into the project it read and updates
only their strips, the Deactivate All buttons and the channel settings window's Go to Output, so that a drag follows
the mouse however many tracks the project has (#1881). A
control's last step answered, its strip shows the engine's value; a refused one reads the project again. Faders,
panners, mute buttons, send levels and switches, direct routing switches and the strip sections' controls show what
automation plays at the cursor (`automation.values`, [automation.md](automation.md), #2874) in place of the static
values.

```
.mixer
  .toolbar.mixer-toolbar    sections="mixerToolbar" fit="room" contextmenu="mixer-toolbar-setup" (mixer windows only)
    #mixer-filter            Set Channel Type Filter, menu #mixer-filter-menu; .checked while a type is hidden
    #mixer-agents            Set Channel Visibility Agents, menu #mixer-agents-menu
    #mixer-find              Find Track/Channel, the selector #mixer-find-menu
    #mixer-undo, #mixer-redo  the mixer's Undo and Redo (pp. 443-444, 450), disabled unless the step next to the
                             position changed mixer parameters
    #mixer-save-snapshot     Save Mixer Snapshot, and #mixer-snapshot-functions with its menu #mixer-snapshot-menu
                             (mixer-snapshots.md)
    .toolbar-section.mixer-transport   the transport buttons (p. 446), in the mixer windows only:
                             [section=transport], #mixer-previous-marker, #mixer-next-marker, #mixer-rewind,
                             #mixer-forward, #mixer-cycle, #mixer-stop, #mixer-start, #mixer-record
    button[zoom]             the zoom palette: width-, width+, height-, height+, disabled at the ends
    #mixer-channel-count     Set Number of Channels, a value field between width- and width+
    #mixer-functions         Functions Menu, menu #mixer-functions-menu
    #mixer-left-zone         Show/Hide Left Zone (windows only)
    #mixer-right-zone        Show/Hide Right Zone (windows only), where the control room shows (p. 520,
                             control-room.md)
    #mixer-layout            Set up Window Layout, the setup pane #mixer-layout-pane
  .mixer-overview[zone-panel=channelOverview]    Channel Overview (mixer windows only), hidden by default:
    .mixer-overview-channels                        the boxes .mixer-overview-box[overview-channel=<id>], .selected
                                                    while their channel is selected
  .mixer-meter-bridge[zone-panel=meterBridge]    Meter Bridge (mixer windows only), hidden by default, contextmenu
                                                 #mixer-meter-bridge-menu
    .mixer-bridge-channel[bridge-channel=<id>]      a cell per metered channel: .mixer-bridge-name and
                                                    .mixer-bridge-meter, with <meter> bars (PPM) or <curve> elements
                                                    .mixer-bridge-wave, one per side (Wave)
  .mixer-fader-section
    .mixer-locked-zone[side=left]    the strips the Zones tab locked to the left of the fader section
    .mixer-channels[channel-width][section-height]   the fader section, scrolled sideways, with the zoom steps
      .mixer-channel[sections=channel][channel=<id>][type=<type>]   a strip per channel it shows
      .mixer-top                     the top row: textdisplay.mixer-channel-name[color] (the track's color, .colored while it has
                                   one, .bright on a bright color) and on an audio or instrument track
                                   button[control=freeze] (Freeze Channel, .checked while the track is frozen)
      .mixer-picture[section=picture]   Pictures, hidden by default; its .picture-overlay carries the track's color at
                                        the picture's intensity
      .mixer-routing[section=routing]   Routing (mixers only): select[param=input] (audio tracks), select[param=output], hidden by default
      .mixer-pre, .mixer-eq, .mixer-strip   Pre, Equalizer and Strip (audio channels), hidden by default (channel-strip.md);
                                        .mixer-strip-header, contextmenu #mixer-chain-menu (strip presets)
      .mixer-inserts[section=inserts]   Inserts (audio channels, top-level busses), hidden by default (insert rack)
                                        (.insert rows, plugin-slots.md) below .mixer-inserts-header,
                                        contextmenu #mixer-chain-menu (FX chain presets)
      .mixer-sends[section=sends]       Sends (audio channels), hidden by default (routing.md)
      .mixer-cue-sends[section=cueSends]   Cue Sends (audio channels; mixer windows and channel settings only), hidden
                                        by default (control-room.md)
      .mixer-direct-routing[section=directRouting]   Direct Routing (audio channels), hidden by default (routing.md)
      .mixer-device-panel[section=devicePanel]   Device Panel (not in the channel settings), hidden by default: a panel
                                        of the MIDI device the channel names (midi-devices.md)
      .mixer-quick-controls[section=quickControls]   Quick Controls, hidden by default (quick-controls.md):
        .mixer-quick-controls-header, contextmenu #mixer-quickcontrols-menu (combined or separate view, Show Automated
        QC Assignments), .mixer-quick-control
      .mixer-notes[section=notes]       Notepad, hidden by default: textarea.mixer-notes-field
      .mixer-fader[section=fader]       Fader: the panner (.mixer-pan), M, S and L (button[control], solo-mute-listen.md), the fader and .mixer-volume
        .mixer-automation              R, W and T (button[control=read], [control=write], [control=trim], automation.md)
        button.mixer-edit               Edit Channel Settings on a track's channel (channel-settings.md)
      .mixer-latency[section=latency]  Channel Latency (audio channels and busses), hidden by default:
        .mixer-latency-value, the total in ms, and button.mixer-latency-overview, Open Channel Latency Overview (#119,
        latency-and-monitoring.md)
```

Pre, Inserts, Equalizer, Strip, Sends, Cue Sends and Direct Routing are in the DOM from the start, but empty: a strip
gets a section's controls when the section is first shown (#3177), so a selector such as `[param="sends.1.level"]`
matches nothing before that.

- **Track Pictures Browser** (`resources/ui/track-pictures.rml`, pp. 195-196, 467): `AppUi::choosePicture` opens it
  in the window of the element that asked for it, for the tracks whose ids its `tracks` attribute gives: a double click
  on a mixer strip's picture section for its track, with Shift for all selected channels, or a double click on a track
  list row's `.track-picture` for that track. Its Factory and User tabs list `track.pictures` with thumbnails; Import
  opens the OS's file dialog (`ui.chooseTrackPictureFiles`) and calls `track.importPicture`, Remove Selected Pictures
  from User Library calls `track.removePicture` for the selected user pictures, and Reset Current Picture clears the
  tracks' pictures in one undo step. Preview opens a pane with the picture, Rotate, a Track Color picker, Intensity and
  Zoom; a drag on the zoomed picture chooses its visible part. OK sends `track.set` with the picture and its
  `pictureSettings` for every track in one undo step, with the color when the picker changed it.

- **Inserts** (p. 477, [plugin-slots.md](plugin-slots.md)): the shared `ui::InsertRack` rack in the strips of audio
  channels and top-level busses, hidden by default until Set up Window Layout shows it. Its menus are
  `#mixer-effect-menu`, `#mixer-insert-menu`, `#mixer-preset-menu` and, on the section's header
  (`.mixer-inserts-header`, p. 478), `#mixer-chain-menu` with the FX chain presets.
- **Channels** (p. 438): the input busses first, then the channels of the tracks from top to bottom (audio,
  instrument, MIDI, group and effect tracks, and folders with a group channel), then the output busses, as in the
  reference, where input and output channels have fixed places. MIDI channels have mute and solo but no fader; busses
  have a fader but no mute or solo (p. 440). The fader goes from silence to the project's maximum volume on the
  volume scale ([widgets.md](widgets.md), #2916), with 0 dB at three quarters of its travel. Its marks
  (`.mixer-fader-scale`: the maximum volume, 0, -6, -12, -24 and -48 dB) stand to its left at the heights of its cap,
  except on the narrowest strips, which have no room for them; the marks to its right are the meter's, on the meter's
  own scale. Its value and dB text show the channel's volume, and a bus's its bus volume (`bus.set` `volume`, which the
  engine applies to the bus in the graph and saves with the project, [busses.md](busses.md)). A double click on the dB
  text types the volume, -inf for silence, as one undo step (#2919).
- **Read, Write and Trim Automation** (pp. 870–871, 888, #122): the strip of a channel of a track has R, W and T
  (`.mixer-automation button[control=read]`, `[control=write]` and `[control=trim]`, icons `track-read-automation.svg`,
  `track-write-automation.svg` and `track-trim-automation.svg`). R shows `.checked` while every automation lane of the
  track reads, is disabled without lanes, and a click sends `automationLane.set` for each lane, reading or not reading
  them all in one undo step. W shows `track.set`'s `writeAutomation` as `.checked`, `.writing` while a pass runs on one
  of the track's lanes as `automation.writing` announces, and `.writing-plugin` too while all of those lanes are plugin
  parameters; the themes color enabled in the record color, writing in the mute's color and plugin-only writing inverted
  (p. 871). A click while it writes punches out (`automation.punchOut` of the track, leaving write on, pp. 872, 885);
  otherwise it sends `track.set` to switch `writeAutomation`, which turns reading on for the track's existing lanes when
  enabling it (p. 871) in the same undo step. T shows `track.set`'s `trimAutomation` as `.checked`, is disabled on a
  track without a channel, and a click sends `track.set` to switch it; the themes color it in the warning color while
  on, and it stays hidden until the user setting `mixer.showTrimAutomation` (off by default) or the Set up Window Layout
  pane's Trim Automation toggle shows it, so the default strips keep R and W alone. Input and output busses have R and W
  without T (#2339): R switches the `read` of every lane of the bus, its pre, equalizer and strip parameters and an
  output bus's direct routing switches, in one undo step and is disabled without lanes;
  W (`.checked` with `bus.set`'s `writeAutomation`, `.writing` while a lane of the bus writes) sends `bus.set`, or
  `automation.punchOut` of the bus on a click while writing ([channel-strip.md](channel-strip.md),
  [automation.md](automation.md)).
- **Freeze Channel** (pp. 220, 991–993): the strip of an audio or instrument track has F beside its name
  (`.mixer-top button[control=freeze]`), lit (`.checked`) while the track plays its freeze file. A click opens the
  Freeze Channel Options dialog for the strip's track in the mixer's own window, or the Unfreeze Channel Options
  dialog while it is frozen, as the inspector's button does in the project window
  ([render-in-place.md](render-in-place.md)).
- **Following the project.** Strips are made again only when the channels shown or their order change; otherwise the
  names, pictures, notes, buttons and faders are set where they are, so a fader being dragged stays under the mouse.
  A drag, wheel turns or a held arrow key on the fader, a knob or a value field is one undo step, sent with
  `EngineBinding::sendStep`; while its steps are on their way, the project read in between doesn't set the control,
  and during a drag the control keeps the mouse's value, so it never jumps back (#716,
  [ui-engine-binding.md](ui-engine-binding.md)). A control made again has no value of its own yet and shows the
  engine's right away, also while a step is on its way; a step the engine refuses reads the project again, so the
  control shows the engine's value. The dB text follows the fader as it moves.
  New strips go through `Docking::arrangeSections`, so they get the user's order and hidden sections.
- **Mute and Solo** (pp. 438, 466). The strips' Mute and Solo buttons go from what they show and show the click at once
  (`.checked`, solo's `.defeated`), as the track list's switches do (#1880): the strips keep the button as clicked until
  a project read or channel change handed on after the command's answer is in, so a read from before it doesn't take the
  click back, and a second quick click switches back. That read or change shows what the engine made of it, such as the
  other channels' solo after an exclusive solo; a refused command, which no read follows, shows the engine's state again
  at once. Another project (`project.reset`) drops the clicks. The Deactivate All buttons and the other linked channels
  of a Q-Link change follow the engine's events.
- **Selection** (pp. 219, 496). A click on a strip selects its channel (`.selected`), Ctrl/Cmd-click toggles it,
  Shift-click selects the range from the last one clicked, and a click in the fader section outside the strips clears
  the selection. A plain press on a selected channel keeps the selection, so a drag moves them all; a plain click on one
  selects it alone. A click on Solo selects its channel only while the user setting `ui.selectOnSolo` (Select
  Channel/Track on Solo, p. 1600, off by default) is on; off, it leaves the selection as it is. A right click on a
  channel that isn't selected selects it alone, for its context menu. A channel of a link group that links the selection
  takes the group's channels along, into the selection and out of it, and a Shift-click range those of every channel in
  it (p. 460, [link-groups.md](link-groups.md)).
- **Sync Selection in Project Window and Mixer** (p. 1600), the user setting `ui.syncSelection`, on by default: selecting
  channels in the lower zone's mixer or a mixer window selects their tracks in the project window and their channels in
  the other mixers, and selecting tracks selects their channels in all of them. `MixerActions::selected` reports what the
  user selected, `Mixer::selectTracks` takes the track selection without reporting it, and `AppUi::syncMixers` hands it
  on once a step after tracks were selected, also the same ones again (a mixer may show a bus instead), so nothing goes
  round in circles and no project is read. Tracks and channels that the
  other side hides or doesn't have (a bus, a track without a channel) are skipped there; when nothing is left, the
  selection there stays, so selecting only a bus, in a mixer or by its row in the track list, keeps the other side's. With Scroll to Selected Channel on, the
  first selected track's strip scrolls into view. A mixer that opens starts with the track selection.
- **Renaming.** A double click on a strip's name, or on the channel settings window's, edits it in place (a
  `<textdisplay>`, [widgets.md](widgets.md)): Return or leaving the field sends `track.set` `name`, or `bus.set` for a
  bus; Escape or an empty name keeps the old one. A drag in the field selects text, one of the name reorders.
- **Visibility and filter** (pp. 442, 454–456). The channel type filter's menu has a check item per type; the agents'
  menu has Show All Channels, Show Only Selected Channels and Hide Selected Channels (disabled while nothing is
  selected), which send `mixer.set` for the hidden set; Show Channels for Tracks with Data, at the Cursor Position and
  between the Locators, which send `mixer.showTracksWithData`; Show Channels that are Connected to the First Selected
  Channel, the leftmost selected one (disabled while nothing is selected), which sends `mixer.showConnected`; and Undo
  and Redo Visibility Change. In a window, the left
  zone's Visibility tab (`Mixer::showVisibility`) has a toggle button per channel
  (`button.mixer-visibility-item[visibility=<id>]`), checked while the mixer shows it. Each sends `mixer.set` for its
  own mixer, and the mixer keeps the change at once, so that changes made before the engine answers all count; it
  reads its view again once the last is answered, and ignores that answer while a newer change is still out. The lower
  zone's mixer follows the project window's track visibility, and a window does with Sync Visibility of Project and
  Mixer ([track-visibility.md](track-visibility.md)).
- **Find Track/Channel** (pp. 449-450) opens a selector with a search field (`input.mixer-find-search`) over the
  channels, hidden ones too, but not those of the types the filter hides; typing narrows it to the names with the
  text, in any case. The channel picked shows again if it was hidden, is selected, and its strip scrolls into view.
- **Zoom palette** (p. 448): Reduce and Increase Channel Width and Reduce and Increase Section Height step the
  view's `channelWidth` and `sectionHeight` with `mixer.set`; the mixer gives the fader section the steps as its
  `channel-width` and `section-height` attributes, and the style sheet (`resources/styles/mixer.rcss`) sizes the strips
  (56 to 160dp wide) and the picture and notepad sections by them. A button is disabled at its end. Set Number of
  Channels (`#mixer-channel-count`) sends `channelCount`: the scrolled strips then each take the fader section's
  width divided by it, which the mixer sets as geometry from data, again whenever the section, the strips or their
  number change; without a number, the field shows how many strips of the width's step fit. A width step turns it off
  again. The channel settings window has no zoom.
- **Zones tab** (pp. 436-437, 443): in a window, the left zone's Zones tab (`Mixer::showZones`) lists every channel of
  the project, each a row (`.mixer-zone-item`) with a dot on each side (`.mixer-zone-dot[zone-lock=left|right]
  [zone-channel=<id>]`, `.checked` while the channel is locked to that side). A click on a dot sends `mixer.set`
  `lockedLeft` or `lockedRight` for its mixer. A locked strip sits in the `.mixer-locked-zone` at that edge of the
  fader section, out of the scrolling, and is always shown, also while hidden or of a filtered type.
- **History tab** (pp. 443-444, 450): in a window, the left zone's History tab (`Mixer::showHistory`) lists the undo
  steps that changed mixer parameters (`history.get`'s `mixer`, [edit-history.md](edit-history.md)), each a row
  (`.mixer-history-step[history-step=<position>]`, `.done` or `.undone`) with its action and time. The line between the
  done and the undone ones (`.mixer-history-grip` with `.mixer-history-line`) is dragged up to undo and down to redo,
  and a click on a row undoes or redoes up to it; each is one `mixer.undo` or `mixer.redo` with `steps`, which the engine
  refuses when a step in between changed no mixer parameters, so a jump never crosses a step the tab doesn't list.
  The toolbar's Undo and Redo (`#mixer-undo`, `#mixer-redo`) send `mixer.undo` and `mixer.redo`, disabled unless the
  step next to the position changed mixer parameters, and Alt+Z and Alt+Shift+Z run them (p. 450). The history is not
  saved with the project.
- **Functions menu** (pp. 461-463): Scroll to Selected Channel, the user setting `mixer.scrollToSelectedChannel`,
  checked as it says: while it is on, selecting a channel scrolls the fader section to its strip, and picking a channel
  on the Visibility tab displays it there and selects it. Copy First Selected Channel's Settings (`channel.copySettings`
  of the leftmost selected channel with settings) and Paste Settings to Selected Channels (`channel.pasteSettings` on
  the selected ones), which leave out MIDI and VCA channels and busses and are disabled while no such channel is
  selected; Zoom, the zoom palette's four steps; Open Audio Connections, in the mixer's window ([busses.md](busses.md));
  Constrain Delay Compensation ([latency-and-monitoring.md](latency-and-monitoring.md)), the user setting
  `audio.constrainLatency`; and EQ/Filter Transition, a submenu whose Soft and Quick items set the user setting
  `audio.eqTransition` and are checked as it says: there the strips' cut filters and equalizers take their changes at
  once instead of gliding ([channel-strip.md](channel-strip.md)). Control Room Cue Channels (p. 462), a submenu per cue
  mix (`#mixer-cue-channels-menu`) that switches its cue channel on and off and asks for its level or click pan in the
  cue value dialog ([control-room.md](control-room.md)). Direct Routing: Summing Mode (pp. 492, 494), a toggle that sets
  Summing Mode for every selected audio channel and output bus with direct routing in one undo step, enabled while one
  is selected and checked while all of them sum ([routing.md](routing.md)). After Fader Listen Mode (pp. 461-462) sets
  the control room's `listenMode` with `controlRoom.set`, checked while it is `afl` and off for `pfl`, and follows
  `controlRoom.changed` ([control-room.md](control-room.md)). Save Selected Channels and Load Selected Channels open the
  file dialog in the mixer's window and then send `mixer.saveChannels` or `mixer.loadChannels` with the selected
  channels in the mixer's order, disabled while no such channel is selected; Reset Mixer Channels sends
  `mixer.resetChannels` with the selected channels, or without any when none is selected; Link Mixer Windows (p. 462)
  sends `mixer.set` `linked` and is checked while the window is linked, and is not in the lower zone's menu. Global
  Meter Settings has the items of a meter's context menu (Hold Peaks, Hold Forever, the meter position and Reset Meters,
  p. 467), which follow the meter settings in both menus.
- **Transport buttons** (p. 446): the toolbar's Go to Previous Marker/Zero, Go to Next Marker/Project End, Rewind,
  Forward, Activate Cycle, Stop, Start and Transport Record run the transport commands through `ui::TransportControls`
  and show the cycle, playing and recording states, in the mixer windows only; the lower zone's mixer and the channel
  settings window have none ([transport-bar.md](transport-bar.md)). The section hides when the toolbar has no room, as
  the project window's toolbar sections do, and the toolbar's context-menu setup pane `#mixer-toolbar-setup` shows and
  hides it; `ui.layout` keeps its order and shown state with the window's sections. The toolbar's sections are the set
  `mixerToolbar`, apart from the project window's `toolbar`, so its presets are its own. The words of its buttons take
  the same width while the transport section can still go, so the section's place depends on the window's width alone,
  and they give way only once it has gone; a mixer window opens at 1260 dp, wide enough for the section and every word.
- **Channel Overview and Meter Bridge** (p. 439): the mixer windows have both above the fader section, hidden by
  default; Set up Window Layout shows and hides them, and `ui.layout` keeps them with the window's strips
  (`windows.<window>.strips.channelOverview` and `strips.meterBridge`). The lower zone's mixer and the channel
  settings window have neither. The Channel Overview shows a box for every channel the fader section shows, in its
  order and with the channel's name; a click selects the channel, Ctrl/Cmd-click toggles it and Shift-click selects
  the range from the anchor, and the fader section scrolls to the channel's strip, so the overview navigates to
  channels that are out of view. The boxes sit in a row that scrolls sideways when there are more than fit. The
  Meter Bridge shows the levels of the channels that have meters, a cell per channel with its name: as PPM, a
  `<meter>` bar per side on the +3 dB digital scale with the strip meters' level and peak mark, or as Wave, one
  `<curve>` per side that draws the highest level of every 50 ms over the last two seconds, the newest at the right.
  The Wave follows the clock, so a steady level keeps scrolling and the tail falls away after playback stops; it does
  not wait for the meter's values to change. Its context menu picks PPM or Wave, the user setting
  `mixer.meterBridgeType` (PPM by default), and follows it when another client changes it.
- **Set up Window Layout** (p. 439): the setup pane ([docking.md](docking.md)) shows and hides the left and right
  zones (in a window) and the strips' sections Pictures, Routing, Pre, Equalizer, Strip, Sends, Cue Sends (in a
  window), Direct Routing, Device Panel, Quick Controls, Notepad and Fader, and reorders them, with Show All, Reset
  All and presets ([docking.md](docking.md)). Its Trim Automation toggle sets the user setting
  `mixer.showTrimAutomation` (off by default), which shows the strips' Trim Automation button
  ([automation.md](automation.md)). In a window it also shows and hides the menu bar, GNUbase's own addition for
  platforms whose title bar has no Show Menu Bar item (p. 55; the reduced menus are in [main-menu.md](main-menu.md)).
  The layout is the user setting `ui.layout`, per window (`mixer1` to `mixer4`, and `project` for the lower zone's).
- **Routing** (pp. 471-473): Input Routing picks what an audio track records: an input bus, or an output bus, group or
  effect channel whose audio doesn't come back to it (`routesTo`). Output Routing picks where a channel plays: an output
  bus, or a group or effect channel whose audio doesn't come back to it, for a MIDI track an instrument; No Bus or Not
  Connected disconnects. Each sends `channel.set` with `input` or `output`; the lists are the inspector's
  (`inputChoices`, `outputChoices`). The channel settings window has no Routing section, as in the reference.
- **Routing selected channels** (p. 471, #636): holding Shift+Alt when picking an Input or Output Routing entry gives
  every selected channel with that kind of routing the same destination, including No Bus. Input Routing changes audio
  tracks only; Output Routing changes audio channels or MIDI channels according to the list used. Selected busses and
  VCA channels have no routing controls and stay as they are. A selected channel whose own routing list does not offer
  the destination is skipped too: selecting tracks with their group and routing them to it changes the tracks while the
  group keeps its output, and a track cannot record a group it plays into. Opening a selected channel's routing list
  keeps the selection, and opening an unselected channel's list selects that channel alone. The modifiers belong to the
  choice, with the mouse or the keyboard, so a plain choice still changes only its own channel. Picking the bus that the
  clicked channel already uses also routes the other eligible selected channels. One `history.transaction` of
  `channel.set` calls makes the eligible changes one undo step; the engine still validates the transaction, and a
  refused choice restores the lists' previous values.
- **Incrementing routing** (p. 471, #636): holding Shift without Alt when picking an Input or Output Routing entry
  assigns consecutive entries of the opened list to selected channels of the same kind, in mixer order, starting at the
  chosen destination. The first selected channel gets that destination even when another selected channel's list was
  clicked. Busses, VCA channels and channels of another kind take no position in the sequence. A channel whose own
  routing list excludes its assigned destination keeps its route; later channels still get their original positions in
  the sequence. No Bus disconnects all eligible selected channels. As with Shift+Alt, the whole choice is one undo step,
  works from the mouse and keyboard, and can start with the destination already shown. When destinations run out, the
  remaining channels keep their routes: this is GNUbase's own choice, since the reference manual does not specify
  exhaustion on p. 471 or in the device-port variant on p. 52.
- **Order** (pp. 496-497). Dragging a channel's name drags the selected channels: the green drop line
  (`.mixer-drop-line`) shows where they go, between the strips, and dropping them there moves their tracks into that
  track's folder, after it when they came from the left, before it otherwise, in one undo step
  (`history.transaction` of `track.move`s), so the track list follows. Busses keep their places, and a folder doesn't
  move into itself. A right click on a strip opens its context menu (`#mixer-channel-menu`) with Move Selected Channels:
  To New Folder (`track.add` `folder` with the selected `tracks`), and To Previous, Next, First or Last Available
  Position, which move the selected channels as one block among the tracks that have a channel, in the mixer's order.
  Its Link Selected Channels and Add VCA Track to Selected Tracks are in [link-groups.md](link-groups.md).
  Any mouse button release in the window ends the drag, also one outside the mixer.
- **Track colors** (p. 1621). A strip's name shows its track's color, which is user data: code sets it as the name's
  `background-color` (and the `color` attribute), and marks the name `.colored`, and `.bright` where dark text has more
  contrast over the color than light text (WCAG 2's relative luminance). Every theme gives the text over it
  ([themes.md](themes.md)). A track color other than `#rrggbb`, which a project file's GNUbase entry can have, counts as
  no color on the strip. Busses and tracks without a color show the theme's.
- **Notes and pictures** (pp. 194-196, 467, 497). The notepad shows the channel's notes; what is typed is sent with
  `channel.set` when the field loses the focus: also on Escape (p. 498), before its strip is made again or the mixer
  goes (its window closing), and before File > Save, Save As and Save New Version, which leave the text fields of every
  window (`ui::ProjectFiles`). Open, New, Revert and Quit leave them too before they ask whether the project has unsaved
  changes, so a note still being typed counts as one. Another project that came in the meantime (`project.reset`) drops
  it, as the inspector does. The picture section shows the track's picture (an `<img>`, or an `<svg>` for SVG files)
  with its rotation, zoom, visible part and track color at its intensity (`showTrackPicture` in
  `src/ui/trackpicture.cpp`); a double click opens the Track Pictures Browser in the mixer's window, for the selected
  channels too with Shift, and OK sends `track.set` in one undo step.
- **Channel Latency** (pp. 498-499, #119, [latency-and-monitoring.md](latency-and-monitoring.md)): an audio channel's or
  a bus's strip has a Channel Latency section, hidden by default and shown from the Set up Window Layout pane. Its
  readout (`.mixer-latency-value`) shows the channel's or bus's total latency in ms, with the samples in its tooltip,
  from the engine's `channel.latency`, which the mixer reads when the project, a slot's plugin, latency constraining or
  the channel's slots, strip limiter or record enable change, or a bus's slots or limiter change; while the total is 0,
  the section's Open Channel Latency Overview button (`.mixer-latency-overview`) is disabled, as the overview is
  available only if latencies are present (p. 498). The button opens the Channel Latency Overview dialog
  (`resources/ui/channel-latency.rml`) for the channel or bus: one row per source of its `channel.latency` — its name,
  its type (insert effect, channel strip module or panner), its latency in ms (an insert's marked `(*)` if its plugin
  has a low-latency mode, `(**)` if not) and in samples — and a Total Channel Latency row.

## Windows and the lower zone

- **Mixer windows** (pp. 437–438): `resources/ui/mixer.rml`, a docking window with the left zone, the main zone
  with the mixer, and the right zone, where the control room shows (p. 520, [control-room.md](control-room.md)).
  `window.mixer` (F3, Studio > Mixer) opens the first one in a window of its own, or closes it;
  `window.mixer2` to `window.mixer4` (Studio > Mixer 2 to 4) the others, each with its own view and layout. Like every
  window, each opens on any monitor and renders at its monitor's scale (architecture.md, "UI shell"). The left zone
  has the Visibility, History and Snapshots tabs at the top of its left zone (`mixer1Visibility` to
  `mixer4Visibility`, `mixer1History` to `mixer4History`, `mixer1Snapshots` to `mixer4Snapshots`,
  [mixer-snapshots.md](mixer-snapshots.md)) and the Zones tab at the bottom (`mixer1Zones` to `mixer4Zones`, p. 439);
  Tab moves the
  focus between the zones (focus zones `left` and `mixer`); in a window of its own, it opens and closes with its mixer
  window. A window the user closes lets go of its mixer. Linked windows (p. 462) scroll as one chain in window order:
  the first starts at the left, each next one where the previous window's visible channels end, and scrolling any of
  them moves them all by the same amount, so several windows on several monitors show all channels of the fader
  section. The chain counts the channels in one list, so a channel a window locks to a side of its fader section
  stays out of its scrolling but still counts where it belongs. The lower zone's mixer is never part of the chain.
- **The lower zone's mixer** (pp. 434–436): the project window's Mixer panel, with the view `lower`.
  `window.lowerZoneMixer` (Alt+F3, Studio > Mixer in Project Window) shows it as the lower zone's tab, or hides the
  lower zone while it shows it; while the panel is in a window of its own, it brings that window to the front with the
  focus. Its toolbar has no left zone button: the project window's left zone isn't the mixer's.

## Channel meters

An audio channel's strip has its meter next to the fader (`.mixer-meter`, reference manual p. 468), a MIDI channel's
strip one without a fader: a `<meter>` per audio channel of the channel's meter (both sides of a mono channel on a
stereo destination), one for a MIDI channel, its notes' velocity, on the +3 dB digital scale (pp. 467-468, 1614), -60 to
+3 dB, with the peak since the last frame and its peak mark, the scale's marks (`.mixer-meter-scale`, 0 to -30 dB every
6 dB, then -40 and -50, and the headroom above 0 dB as a red line, `.meter-headroom`, p. 534) between the fader and the
bars, and under it, beside the fader's volume, the Meter Peak Level
(`.mixer-peak`), the highest of those maxima, which a click resets: every channel's (`meter.reset` with `meters`
`channels`), not the master meter's. The bars come once the engine measured the channel, after it first played. The
mixers read them through `ui::MeterReader`, the UI's one reader of the meters, which the right zone's meter display
shares ([metering.md](metering.md)). A VCA fader's meter sums its channels' outputs after their faders and panners,
whatever `meter.position` says ([link-groups.md](link-groups.md)). The input and output channels' strips, the busses',
have their bus's meter, and over it a clipping indicator (`.mixer-clip`, p. 468), which turns
`.clipped` once the bus's peak maximum reached 0 dBFS and stays so until the meters are reset: a click on it resets
them as a click on the peak level does.

A right click on a meter opens its Global Meter Settings (`#mixer-meter-menu`, p. 467), the user settings that every
mixer's meters follow: Meter Peak - Hold Peaks (`meter.holdPeaks`, on by default) shows the peak marks; Meter Peak -
Hold Forever (`meter.holdForever`) makes a mark the peak maximum, until a reset; without it a mark holds a peak for the
Meters' Peak Hold Time (`meter.peakHoldTime`, 500 to 30000 ms, 2000 by default, on the preferences' Metering page, p.
1614) and then falls to the level, and a reset starts it again. The UI holds the marks, from the peaks of each frame.
Reset Meters resets the channels' maxima, as a click on the Meter Peak Level does. Meter Position - Input, Post-Fader
and Post-Panner (`meter.position`, `[meter-position]`, checked as the setting says) choose where the engine measures the
channels ([metering.md](metering.md)); after the panner by default. The bars fall back from a peak by the Meters'
Fallback (`meter.fallback`, 1 to 100 dB per second, 20 by default, on the preferences' Metering page, p. 1614), and
below their -60 dB end to silence: the UI keeps each bar's level and lowers it by the time since its last frame.

## Not yet

Channel visibility configurations and the Functions menu's Link Sections to Configurations, which needs them: the
mixers have no channel visibility configurations yet. The windows' places are kept in `ui.layout` and workspaces
([workspaces.md](workspaces.md)).

## Checks

- `tests/mixerviews_tests.cpp`: each mixer's hidden channels and types, sorted and in the filter's order, kept per
  mixer, refused for unknown ids, types and mixers, not undo steps, without channels that are gone, and saved and
  loaded; a set or visibility command that leaves the view as it is changes nothing, leaving the revision, the history
  and the events alone; each mixer's zoom steps, refused outside 1 to 5, kept by Undo Visibility Change and saved; each
  mixer's number of channels, turned off by a width step unless given with it, refused outside 0 to 64 and saved; each
  mixer's Zones tab's locks, sorted and once each, on one side only, refused for unknown ids, always shown also while
  hidden, kept by Undo Visibility Change, without channels that are gone, and saved and loaded; each mixer's last ten
  visibility changes undone and redone, without the sets that change nothing, and the track list's changes to the lower
  mixer undone one at a time; the agents showing the channels of the tracks with parts anywhere, at the cursor and
  between the locators, and those connected to a channel; notes and pictures as undo steps, copied with a track, saved
  and loaded; a picture embedded in the file and extracted next to it once the original is gone, kept by
  `media.cleanup`, and referred to relative to the file when not embedded, so it loads from a folder that moved.
- `tests/trackpictures_tests.cpp`: the track picture library lists the factory pictures and imports PNG, JPEG, BMP and
  SVG pictures into the user library under their own or free names, keeps the same picture once, refuses what isn't a
  picture, is too large or can't be read without copying any, removes user pictures and refuses factory ones and files
  outside the library; a track picture's rotation, zoom, pan and intensity are defaults, refuse out of range, stay when
  not given, are saved and loaded with the project, copied by `track.duplicate`, undone and reset with the picture.
- `tests/mixerwindow_tests.cpp`: the mixer's R and W buttons on a track's strip, and on busses without T: R switches every
  lane's read flag in one undo step and is disabled without lanes; W switches the track's write enable, turns reading on
  for existing lanes, shows enabled and writing, punches out on a click while writing, shows plugin-only writing
  inverted, and follows another client's changes (#122). The Trim Automation button is hidden until
  `mixer.showTrimAutomation` (or the Set up Window Layout toggle), switches `track.set`'s `trimAutomation`, follows
  another client's changes, and has a translated tooltip with the other automation buttons in pseudo mode (#122).
- `tests/mixerwindow_tests.cpp` drives the app with `ui::Automation`: the Zones tab in a window's left zone locks a
  channel to the left or right of the fader section, where its strip stays out of the scrolling and shown while hidden,
  and takes the lock off again; the History tab lists the mixer parameter changes with the line between the done and the
  undone ones, a click on a row and a drag of the line undo and redo up to there without ever crossing a step the tab
  doesn't list, and the toolbar's Undo and Redo with Alt+Z and Alt+Shift+Z move only mixer parameter changes, disabled
  while the adjacent step is none; F3 opens a mixer window with the busses and the channels in the track list's order
  and closes it again; tracks added, renamed, moved and removed by the engine show at once; the fader, the dB text and
  the mute and solo buttons both ways; two windows, the Visibility tab and the type filter hiding channels in one window
  only, Show All Channels and undoing and redoing it, and `mixer.set` from the engine; Find Track/Channel listing the
  channels but the filtered types, narrowing them as typed, and showing a hidden channel and scrolling to channels
  outside the view; Alt+F3 showing the lower zone's mixer with its own view and hiding the zone again; a closed window
  letting go of its mixer; the setup pane's Pictures, Notepad and Fader, notes from the engine and typed in the notepad,
  and dropped when another project loads, kept on Escape, a save from the project window, a strip made again and the
  window closing, a note being typed making Revert ask about unsaved changes, a picture shown and removed, chosen in the
  Track Pictures Browser that a double click opens in the mixer window, also for the selected channels with Shift, two
  visibility changes within one step, a name drag ended outside the mixer moving nothing, the Visibility tab in a window
  of its own opening and closing with its mixer window, and channel names dragged onto others reordering the tracks,
  while busses stay. Strips are selected with a click, Ctrl-click and Shift-click, and cleared by a click outside them;
  Find Track/Channel selects the channel it finds; the agents' Show Only Selected and Hide Selected Channels work on the
  selection and are disabled while nothing is selected; the data agents show the channel of the track with a part, and
  Connected the first selected channel and its output bus; a strip's context menu's Move Selected Channels moves the
  selected channels as one block (To New Folder, Previous, Next, First, Last Available Position); and dragging several
  selected channels shows the drop line and moves them all there. An input or output bus's strip has a fader, which
  sends `bus.set` `volume` as one undo step that comes back with `bus.volume.changed`, so that each step of a bus fader
  drag costs the views that show no bus name or ports no project read either, and the MIDI channel's strip still has
  none. The Routing section lists the input busses, and the output busses and the group and effect channels a channel
  can play into, an instrument for a MIDI track, sends `channel.set` and follows the engine. A strip's name shows its
  track's color as `track.set` changes it, marked bright or not, and the theme's once the color is gone. A fader and a
  send's level dragged and the panner turned while the engine answers late follow the mouse, never back, end where the
  engine is, and are one undo step; values set through MCP show at once, and during a drag when it ends. A fader step
  the engine refuses, its track being gone, shows in the command log, leaves no undo step and, once an undo brings the
  track back, the strip made again shows the engine's volume; a strip made again while its fader's step is in flight
  shows the engine's volume at once, not the widget's default. The lower zone's mixer in the default theme, with colored
  and plain names, is compared with the golden image `lower-zone-mixer.png`. The Channel Latency section, shown from the
  setup pane, reads a channel's or a bus's total latency from `channel.latency` as a limiter in a slot reports its 1 ms
  and the strip's limiter adds its look-ahead, the Open Channel Latency Overview button opens the dialog with the insert
  and panner rows and the total in ms and samples and is disabled while there is no latency (#119,
  [latency-and-monitoring.md](latency-and-monitoring.md), `tests/channellatency_tests.cpp`). On an output bus its
  readout turns off when latency constraining does.
- `tests/inserts_ui_tests.cpp` checks the mixer's Inserts section: hidden until Set up Window Layout shows it, the
  shared rack's effect selector, control panel, bypass, deactivate, split destinations and slot context menu, the same
  rack in the channel settings window replacing an effect in one undo step, and its pseudo-localization audit.
- `tests/mixerwindow_tests.cpp`: the zoom palette's buttons widening and narrowing the strips to their ends, where they
  are disabled, and making the notepad taller and lower, as `mixer.set` from the engine does; the Functions menu's
  Zoom items, Copy First Selected Channel's Settings and Paste Settings to Selected Channels (disabled without a
  selection, leaving out a selected MIDI channel), Constrain Delay Compensation following the user setting both ways,
  and Open Audio Connections in the mixer's window; Set Number of Channels showing how many strips fit, a number typed
  into it and one from `mixer.set` sharing the section's width out among that many strips, and a width step turning it
  off; the Functions menu's Global Meter Settings setting Hold Forever and following the meter settings.
- `tests/mixerfunctions_tests.cpp` and `tests/mixerfunctions_ui_tests.cpp`: `mixer.resetChannels` resets the given
  channels and busses, or all of them without any, in one undo step, and refuses unknown ids; `mixer.saveChannels` and
  `mixer.loadChannels` keep the channels' settings in a file and apply them to the given channels in the order given,
  refusing MIDI and VCA channels, busses and files that aren't a mixer channel settings file; and the Functions menu's
  Scroll to Selected Channel toggle, which displays and selects a channel picked on the Visibility tab, Reset Mixer
  Channels on the selection or on every channel, Save and Load Selected Channels through the file dialog in the mixer's
  window, and EQ/Filter Transition, whose Soft and Quick items save the user setting `audio.eqTransition`, whose checks
  follow it when the engine changes it, and whose item already set keeps its mark when clicked. The Quick Controls
  section header's Show Quick Controls as menu switches its strips between combined and separate layouts, its Show
  Automated QC Assignments opens the strip's automated parameters' automation tracks without an undo step, and the
  header and menu are translated in pseudo mode.
- `tests/mixerwindow_tests.cpp`: Shift+Alt routing with the mouse and the keyboard, including a bus already selected, No
  Bus, plain choices after modified ones, mixed channel selections, MIDI outputs, one-step undo and redo, routing to a
  selected group while it keeps its output, and skipping a selected audio input whose own list excludes the source.
  Shift-only routing increments audio outputs, audio inputs and MIDI outputs in mixer order, including a choice already
  shown, skips incompatible channels and unavailable assignments, and leaves routes beyond the last destination
  unchanged; undo and redo cover the whole change as one step.
- `tests/meterpanel_tests.cpp`: an audio channel's strip meter shows no bars and `-inf` before it played, then a bar
  per side at the sine's level with its peak mark, in the frame that the master meter shows the same peak;
  a MIDI channel's has no bars until a note played and then one bar at the note's velocity, and a click on the peak
  level resets the channels' maxima, not the master meter's. A strip's bars go from -60 to +3 dB, and its scale's marks
  sit at their levels' heights beside them. The Global Meter Settings menu: a mark that holds the peak
  for the peak hold time while the level falls and then falls, Hold Forever's mark at the maximum past that time, Reset
  Meters, Hold Peaks off without marks, and Meter Position, which sets `meter.position`, follows it, and moves the bar
  to the level measured there. A strip's bar falls back from a peak by `meter.fallback`, not at once. The input and
  output channels' strips show their busses' meters and clipping indicators, which light above 0 dBFS, stay lit and go
  dark with a click.
- `tests/mixerviews_tests.cpp`: linked mixer windows share what they hide, their filter and their zoom, a window that
  links later joins the chain's state, the lower zone's mixer refuses to link and stays out, the visibility agents
  and Undo Visibility Change reach the linked windows, undo and redo act on the chain as a whole, a synced track list
  change reaches the linked windows, a window that unlinks stops following, and `linked` is saved and loaded with the
  project.
- `tests/mixerwindow_tests.cpp`: Link Mixer Windows in the Functions menu links two mixer windows; the second starts
  where the first one's visible channels end, scrolling either one moves the other by the same amount, hiding a
  channel or a type reaches both windows, a channel locked in one window doesn't shift the chain, and the lower
  zone's mixer stays unlinked.
- `tests/mixercontrols_ui_tests.cpp`: the volume scale (#2916): the fader's cap at a few levels, drags to the bottom,
  which render silence, its marks at the cap's heights, the wheel around it, Ctrl-click and Shift, and the same for a
  send level knob; linked channels' offsets through silence; a knob's tooltip with its value at rest, dragged, turned
  and changed with the keyboard, and values typed into knobs and under the fader (#2919); the equalizer's curve display
  and the gain reduction bars ([channel-strip.md](channel-strip.md)).
- `tests/mixerwindow_tests.cpp`: a strip's name is bright at the threshold colors (`#757575` not bright, `#767676` and
  upper-case `#F0E060` bright); a track color that isn't `#rrggbb` counts as no color on the track's mixer strip; and
  the mixer's Mute and Solo show their click at once while the engine is held, keep it against a project read from
  before the clicks, switch back on a second click, and show the engine's state again after a refused command.
- `tests/trackselection_ui_tests.cpp`: Sync Selection in Project Window and Mixer, both ways
  ([track-list.md](track-list.md)).
- `tests/mixerwindow_tests.cpp`: a track's and a bus's name typed into their strips and the channel settings window,
  applied with Return, on leaving the field and when the strip goes, kept with Escape and an empty name, and undone.
- `tests/mixerwindow_tests.cpp`: Select Channel/Track on Solo (`ui.selectOnSolo`) selects the channel on a click on Solo
  only while the preference is on, and off leaves the selection, also a multi-selection, as it is.
- `tests/mixerwindow_tests.cpp`: the Direct Routing section shows with Set up Window Layout, slot 1 mirrors and is the
  channel's output, picking and activating a destination switches slots, Summing Mode in its context menu lets several
  play, the destination lists leave out destinations other slots of the channel use and offer them again when cleared,
  slot 1's destination changes the output, and another client's change shows (see [routing.md](routing.md)).
- `tests/mixerwindow_tests.cpp`: `window.lowerZoneMixer` brings the lower zone mixer's window to the front while the
  panel is in a window of its own, and its description says so.
- `tests/mixerwindow_tests.cpp`: the mixer window's Channel Overview shows a box per shown channel, follows its
  channels' order, names and the visibility changes, selects a channel on a click, Ctrl-click and Shift-click, and
  scrolls the fader section to a strip out of view; the Meter Bridge shows a cell per metered channel, its PPM bars
  with the strip meters' levels and peaks, switches to Wave from its context menu or from `mixer.meterBridgeType`
  set by another client, follows the menu's checks, and comes back shown after the window closes and opens again;
  as Wave, a steady tone fills the whole width after two seconds and keeps scrolling while the level stays the same,
  and silence empties the curves again; both panels are in the mixer windows only and have no untranslated text in
  pseudo mode.
- `tests/mixerwindow_tests.cpp`: the mixer window's toolbar is one row at its default size with every control inside
  the window and every button's text whole, its transport section shown; its transport section hides when it has no
  room, while the buttons' words keep their width and give way only then, and it shows again back at the default size;
  from 900 dp to the default in steps of 20 dp two draws at each width leave the section in the same state, shown from
  one width on; the toolbar's setup pane shows and hides the transport section, and its presets are apart from the
  project window's.
- `tests/mixerwindow_tests.cpp`: the mixer window's toolbar transport buttons go to the markers, rewind and forward,
  cycle, start, record and stop, and show the transport's state also when another client changes it; the lower zone's
  mixer has none; the Functions menu's After Fader Listen Mode sets the control room's `listenMode` and follows it.
- `tests/mixerwindow_tests.cpp`: the window's toolbar, its audio, MIDI, VCA and bus strips with every section shown, its
  menus and pop-up menus, and its Visibility, Zones, History and Snapshots tabs are audited in pseudo mode, with
  channel, track, bus, group, snapshot and parameter names as user data and fixed options still checked.
