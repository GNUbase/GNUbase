# Preferences

The preferences dialog (#162, reference manual pp. 1593-1625) shows the user settings that are preferences
([settings.md](settings.md)) on the reference's pages and changes them through the settings commands, so MCP and Lua
scripts can do all it does. Its presets keep complete or partial sets of preferences. Which settings are preferences
is part of their definitions (`settings::Definition::preference`, `settings.list` reports it), so the engine keeps
presets to preferences and clients can tell them from the settings that have a place of their own.

## Engine

- **`settings.set` with `values`** changes several settings at once, values by key, in one write of the settings file:
  all of them or, if one isn't a setting or doesn't fit its schema, none (`settings::Store::set`). It returns the
  settings' values and emits one `settings.changed` with those that changed. `key` and `value` change one setting as
  before; a call gives either.
- **Presets** are the user setting `preferences.presets` (in `settings.json`): by name, the values of the settings each
  one sets, all the preferences or only some. `preferences.savePreset {name, values}` saves one, replacing a preset of
  that name; every value must be a preference that fits its schema, so a preset never holds a setting that has a place
  of its own, such as `audio.device` or `ui.layout`. `preferences.renamePreset {name, newName}` and
  `preferences.removePreset {name}` do what they say, and fail for a preset that doesn't exist or a new name that is
  taken. They change the setting from its value in the file (`Store::modify`), so presets another GNUbase process saved
  meanwhile stay, and emit `settings.changed`. A preset applies with `settings.set {values = preset}`; saving one
  changes no preference.

## The dialog

- **Opening it.** Edit > Preferences... (`window.preferences`) shows `resources/ui/preferences.rml` in the settings
  window ([settings-window.md](settings-window.md)), where changes apply at once; the UI command `dialog.preferences`
  opens it as the reference's dialog, modal, in the window it runs in. The manual names no key for it, so neither has
  one. Running the command while the dialog is open brings it and the window it is in to the front (`AppUi::openOnce`,
  #2962).
- **Pages.** A tree on the left, in the reference's order, with the pages that have preferences in GNUbase; a page whose
  own preferences GNUbase doesn't have yet would only hold the pages under it. Each preference is a check box, a
  drop-down list or a number field, from its setting's schema, labelled as in the manual:
  - Editing: Display Warning before Deleting Non-Empty Tracks (`ui.removeTracksWarning`), Default Track Time Type
    (`editing.defaultTimeBase`), 'Edit Solo'/'Record in MIDI Editors' Follow Focus (`editing.soloRecordFollowFocus`, off
    by default, [midi-recording.md](midi-recording.md)), Range Tool Splits Partly Selected Events
    (`editing.rangeToolSplitsPartlySelectedEvents`, [range-editing.md](range-editing.md)), Use Up/Down Navigation
    Commands for Selecting Tracks only (`ui.upDownSelectsTracksOnly`), Enable Record on Selected MIDI Track
    (`editing.recordSelectedMidi`, on by default) and Audio Track (`editing.recordSelectedAudio`, off by default,
    [midi-recording.md](midi-recording.md)), Track Selection Follows Event Selection (`ui.trackSelectionFollowsEvents`,
    off by default, [track-list.md](track-list.md)), Select Channel/Track on Solo (`ui.selectOnSolo`, off by default,
    [solo-mute-listen.md](solo-mute-listen.md)), Sync Selection in Project Window and Mixer (`ui.syncSelection`, on by
    default, [mixer-window.md](mixer-window.md)), Drag Delay (`editing.dragDelay`,
    [parts-and-events.md](parts-and-events.md)). Audio: Treat Muted Audio Events like Deleted
    (`editing.treatMutedAudioLikeDeleted`, [comping.md](comping.md)), Use Mouse Wheel for Event Volume and Fades
    (`editing.wheelEventVolumeAndFades`, [volume-curves.md](volume-curves.md)), Enable Automatic Hitpoint Detection
    (`editing.automaticHitpointDetection`, [hitpoints.md](hitpoints.md)), On Import Audio Files
    (`editing.onImportAudio`) and its settings, Copy Files to Project Folder, Convert to Project Sample Rate, Split
    Channels and Name Format (`editing.importAudio*`, [file-import.md](file-import.md)), On Processing Shared Clips
    (`editing.onProcessingSharedClips`: openOptionsDialog, createNewVersion or processExistingClip,
    [offline-processing.md](offline-processing.md)). MIDI: Legato Overlap (`editing.legatoOverlap`), Legato Mode:
    Between Selected Notes Only (`editing.legatoBetweenSelected`). Tool Modifiers: each action's modifier keys
    (`ui.toolModifiers`, over the defaults that `ui::EventDisplay::defaultToolModifiers` has; the dialog keeps only
    those that differ), chosen from a list or, as in the reference (p. 1574), by holding the keys and clicking the
    action's Assign (Ctrl or Cmd, Alt, Shift). Either way, when another action of the same tool already has those keys,
    the dialog asks first (p. 1602), naming the tool, that action and the keys; Replace gives them to the action and
    leaves the other without any, and Cancel changes nothing (a list puts itself back). Tools: Show Toolbox on
    Right-Click (`ui.toolboxOnRightClick`), Show Notification when Switching Tool Mode with Key Command
    (`ui.toolSwitchNotification`). Zoom: Zoom Tool Standard Mode: Horizontal Zooming Only (`ui.zoomToolHorizontalOnly`,
    [tools.md](tools.md)).
  - Editors: Use Drum Editor when Drum Map is assigned (`editing.useDrumEditor`, [drum-editor.md](drum-editor.md)),
    Double-click opens Editor in a Window/in Lower Zone (`editing.doubleClickOpensEditorIn`,
    [midi-editors.md](midi-editors.md)).
  - Event Display: Show Event Names (`ui.showEventNames`), Hide Truncated Event Names (`ui.hideTruncatedEventNames`),
    Highlight Borders of Selected Events (`ui.highlightSelectedEventBorders`), Event Opacity (`ui.eventOpacity`),
    Smallest Track Height to Show Data and to Show Name (`ui.smallestTrackHeightForData`,
    `ui.smallestTrackHeightForName`; [event-display.md](event-display.md)). Audio: Append Clip Name to Event Name
    (`ui.appendClipName`), Waveform Brightness (`ui.waveformBrightness`). Folders: Show Data on Folder Tracks
    (`ui.folderData`), Apply Color of Folder Track Automatically (`editing.applyFolderColor`). MIDI: Part Data Mode
    (`ui.partDataMode`: Off, Lines and Scores), Show Controllers (`ui.showControllers`), Note Brightness
    (`ui.noteBrightness`), Controller Brightness (`ui.controllerBrightness`). Markers: Show Marker Lines
    (`ui.markerLines`).
  - General: Auto Save, Auto Save Interval, Maximum Number of Auto Save Files (`project.autoSave*`), Maximum Undo
    Steps (`editing.maxUndoSteps`, [edit-history.md](edit-history.md), p. 112), Copy Audio into Project Files
    (`project.embedMedia`, [project-files.md](project-files.md)), Run Setup on Create New Project
    (`project.runSetupOnCreateNewProject`, [project-setup.md](project-setup.md), p. 128), Open Last Project on Startup
    (`project.openLastProjectOnStartup`, [project-files.md](project-files.md), p. 1609), Language (`ui.language`,
    [localization.md](localization.md), p. 1608), which lists the translations there are and takes effect after a
    restart.
  - MIDI: Chase Events for notes, controllers, program changes and pitch bend, and Chase not limited to Part Boundaries
    (`midi.chase*`); Reset on Stop (`midi.resetOnStop`, [midi-output.md](midi-output.md), p. 1610), which resets
    instruments and open MIDI ports when playback stops; Never Reset Chased Controllers
    (`midi.neverResetChasedControllers`, [playback.md](playback.md), p. 1610), which leaves the pedals, modulation and
    pitch bend as playback left them at a stop or a jump; Length Adjustment and Insert Reset Events after Record
    (`midi.lengthAdjustment`, `midi.insertResetEvents`, [midi-recording.md](midi-recording.md), p. 1610). MIDI Filter:
    the Record section's message types, the channels and the controllers (`midi.recordFilter`), and the Thru section's
    message types (`midi.thruFilter`). MIDI File: the Export
    Options (`midi.export*`) and Import Options (`midi.import*`, [file-import.md](file-import.md)).
  - Metering: Meters' Peak Hold Time (`meter.peakHoldTime`) and Meters' Fallback (`meter.fallback`),
    [mixer-window.md](mixer-window.md). Appearance, the scales' color handles (`meter.colorHandles`), which the page
    edits as the meters draw them: a Scale list, Add and Remove, and a handle's level and colors
    ([metering.md](metering.md), pp. 467-468 and 1614). The colors new handles take (`meter.colorHandleColors`) are no
    preference: nothing in the dialog edits them.
  - Record: Stop after Automatic Punch Out (`audio.stopAfterPunchOut`; switched off during the post-roll, playback goes
    on; `tests/recording_tests.cpp`). Audio: Audio Pre-Record Seconds (`audio.preRecordSeconds`), and the Broadcast Wave
    strings, Description, Author and Reference (`audio.broadcast*`, p. 1615, text fields). MIDI: Record-Enable
    allows MIDI Thru (`midi.recordEnableThru`, p. 1615), Snap MIDI Parts to Bars, MIDI Record Catch Range in ms, Retrospective Record Buffer Size in Events (`midi.snapPartsToBars`,
    `midi.recordCatchRange`, `midi.retrospectiveEvents`), Replace Recording in Editors (`midi.replaceInEditors`,
    p. 1616), and ASIO Latency Compensation Active by Default
    (`midi.latencyCompensationDefault`, on by default, [midi-recording.md](midi-recording.md);
    `tests/preferences_tests.cpp`).
  - VST: Control Room ([control-room.md](control-room.md), pp. 1624–1625): Show Control Room Volume in Transport Panel
    (`audio.controlRoomShowVolume`, on by default), Use Phones Channel as Preview Channel
    (`audio.controlRoomPhonesPreview`) and Exclusive Device Ports for Monitor Channels
    (`audio.controlRoomExclusiveMonitorPorts`).
  - Transport: Playback Toggle Triggers Local Preview (`transport.playbackToggleLocalPreview`, p. 1616), on by default,
    which makes Space play or stop the selected pool clip, or the audio file selected in the
    [media rack](media-rack.md), locally instead of toggling playback ([pool.md](pool.md)), and
    User-definable Frame Rate (`transport.userFramesPerSecond`, p. 1616), the frame rate of fps (User) in the event
    display, editors, info lines, markers window, transport and snap grid, from 1 to 1000 frames per second, 30 by
    default ([snap.md](snap.md)).
  - User Interface: Application Scaling (`ui.scale`) and the theme (`ui.theme`), which lists the themes there are with
    the names they carry ([themes.md](themes.md)). Track & Channel Colors: Auto Track/Channel Color Mode
    (`editing.autoTrackColor`), and Colorize Tracks and Channels: Selection Brightness, Tracks, Folder Tracks, Mixer
    Channels, Color Strength and Show Color for Selected Channel (`ui.selectionBrightness`, `ui.colorize*`,
    `ui.colorStrength`, `ui.showSelectedChannelColor`, [colors.md](colors.md)).
  - Audio, the reference's page of the audio system's preferences (p. 1622): Mute Pre-Send when Mute
    (`audio.mutePreSends`), Default Send Level (`audio.defaultSendLevel`), Group Channels: Mute Sources as well
    (`audio.groupMuteSources`, [solo-mute-listen.md](solo-mute-listen.md)), Auto Monitoring
    (`audio.autoMonitoring`).
- **Not preferences.** User settings that have a place of their own stay there, and their definitions say so by leaving
  the preference flag off: Studio Setup's devices and ports, the meter display's scale and alignment level, which the
  display edits, the markers window's options, the tempo track's type of new tempo events and Tap Tempo Mode, the
  layout, presets and sizes the UI keeps. Every setting with the flag must be on a page, and every setting on a page
  must have it (`tests/preferences_tests.cpp` checks both), so a feature that adds a preference flags it and adds it to
  the dialog's `pages` table.
- **Apply, OK, Cancel, Defaults.** Apply sends what the pages changed, in one `settings.set` with `values`, and shows
  what the engine has then; OK does the same and closes, and Enter anywhere in the dialog is OK, as in every dialog
  (`ui/popupwidgets.cpp`); Cancel and Escape drop it. Defaults puts the shown page's preferences back to their defaults
  in the dialog, for Apply or OK to send. A number that isn't one keeps the dialog open with the message in
  `#preferences-message`, as does what the engine refuses, and then nothing changes.
  - **Only what changed.** What a page shows counts as a change only when it differs from what the engine has, in the
    form the dialog shows it: numbers as the text their fields show, so one a field rounds doesn't come back rounded,
    and the MIDI filter's lists as sets, since the dialog fills them in its own order. A page that shows part of a
    setting keeps the rest of it: the Tool Modifiers page sends `ui.toolModifiers` with the overrides of the actions it
    doesn't list, which a newer GNUbase, MCP or Lua can have set.
- **While it is open.** The dialog follows `settings.changed`, so a setting a script or an MCP client changes shows up
  in it at once; what the user changed in a page and hasn't applied stays. A page that renders again this way has new
  controls, so the Tool Modifiers question looks them up when it is answered, not when it was asked, and its Cancel
  puts the list back to what the page has then.
- **Presets.** The Preference Presets list, a name field, Save, Rename and Delete. Save keeps what the dialog shows,
  applied or not, on every page, or with Save marked preferences only on the pages marked in the Save column that then
  shows in the list of pages. Choosing a preset puts its values into the dialog; the preferences it lacks keep what the
  dialog shows, and Apply or OK sends them. Rename gives the chosen preset the name in the field; Delete removes it.
  What the engine refuses, such as Delete with no preset chosen, shows its message and changes nothing, not even the
  name field.
- **Lua.** The dialog finds the themes with `gnubase.ui.themes()` (returns `themes`, each with its `id` and the name
  to show for it), the default tool modifiers with `gnubase.ui.toolModifierDefaults()` (returns `modifiers`) and the
  meter scales with `gnubase.ui.meterScales{alignment}` (returns `scales`, each with its `id`, the `name` to show for it
  and its range, `min` and `max`), which `app::AppUi` adds to the UI's Lua.

## Not yet

- The reference's other preferences: each comes with the feature it belongs to, and goes onto its page then.
