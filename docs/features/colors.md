# Colors

Track and event colors, the project's color set and colors for new tracks (#94, reference manual pp. 112–119, 214,
1621). Colors are `#rrggbb` strings; a track without one has the default color, an event or part without one follows
its track's.

## In the engine

- **Track colors** are the track's `color` (`track.add`, `track.set`; null is the default color). Folders can pass
  theirs on to the tracks inside with the user setting `editing.applyFolderColor` ([folder-tracks.md](folder-tracks.md)).
- **Event and part colors** (pp. 114–115): audio events and MIDI parts have a `color` too, null by default, which
  means they follow their track's color. `event.set` with `color` gives selected events and parts a color of their
  own, also locked ones, so they no longer follow the track; `color` null makes them follow it again (Set Event Color
  to Track). Pieces of a split event, copies and duplicates keep the color, and so do the parts Dissolve Part and
  Bounce MIDI make (a bounced part has the first part's).
- **The color set** (pp. 115–118) is the project's list of named colors that colors are picked from: `colors` in
  `project.get`, at least one `{name, color}`. New projects have the factory set of 16 colors
  (`project.factoryColors`). `project.set` `colors` replaces the set, one undo step, and `project.changed` announces
  it. `project.new` gives a new project the user setting `editing.defaultColors` (p. 118), a set as `project.set`
  takes it, or the factory set while it's empty, as it is at first; a template keeps its own. The project the engine
  starts with gets it too (#2119), since the start screen's Close, headless runs and MCP clients stay in it: when the
  settings hold a default color set or a Default bus preset, the engine queues a `project.new` before any command.
- **Colors for new tracks** (pp. 214, 1621): the user setting `editing.autoTrackColor` chooses the color `track.add`
  gives a track when no `color` is given: `default` (the default color, the default), `previous` (the color of the
  track above it in the list: the one before it among its siblings, or the last track inside that one if it's a
  folder, or the folder it's added to), `previousPlusOne` (the color after that one in the color set, around at the
  end; the set's first color when that one has none or one outside the set), `lastApplied` (the color `event.set`
  last gave events or parts, not part of undo or the file and kept when another project is opened or a new one made)
  or `random` (a color of the set). With `editing.applyFolderColor`, a folder's color wins inside it. Add Track,
  importing audio files and the other ways to add a track go through `track.add`; the MIDI tracks Dissolve Part and
  Merge MIDI in Loop add get the same color (`newTrackColor` in `src/engine/document/projectmodel.h`).
- **DAWproject:** a track's color is its `color` attribute, an event's or part's own color its clip's; project.xml
  without GNUbase's entry gives them back. The color set and which events follow their track are GNUbase's
  (`gnubase.json`); a project from project.xml alone has the factory set.

## In the project window

- **Track list** ([track-list.md](track-list.md)): each row's `.track-color` strip, at its left edge, has the track's
  color as `background-color` and in its attribute `color` (neither for the default color, which shows nothing; the
  themes select strips with a color by the attribute, #1314).
- **Event display** ([event-display.md](event-display.md)): `<event-lanes>` fills each event and part with its own
  color, or else its track's, and with the style sheet's `color` when neither has one (`TimeSpan::color`,
  [canvas.md](canvas.md)); folder data blocks and the overview line show the same colors. Muted and selected events
  are drawn over them by the style sheets as before. Audio events' waveforms are in the same color where the theme
  tints own colors; the waveforms in an audio part are in the part's color, its own or else its track's, never in
  their events' colors. The themes show events tinted: a translucent body in the color, the outline and the
  waveform in a lighter shade of it, darker in the light theme, and selected events lit over it (#1312).
  The tint outlines colored events also where the theme gives uncolored ones no outline, and waveforms, fade lines,
  marker events and part marks keep the events' inset off their lanes' edges too (#1332, [canvas.md](canvas.md)). Muted
  events' names and notes are dimmed by the themes as their bodies are (#1830).
- **Select Color for Selected Tracks or Events** (pp. 112–115): the toolbar's `#select-color` opens `#color-menu`, which
  `ui::ColorMenu` (`src/ui/colormenu.h`) fills from the color set each time it opens: a swatch and the name per color
  with the user setting `ui.selectColorsByName` (Select Colors by Name, p. 118), otherwise swatches only, ten to a row,
  each with its color's name in its attribute `title` as its tooltip, the menu with the class `swatches`. It follows the
  setting at once, also in the Choose Track Color and Choose Event Color panes below. With events selected in the
  display, a color goes to them (`event.set`) and the first item, Set Event Color to Track, makes them follow their
  track again; otherwise the color goes to the selected tracks, one undo step "Colorize Tracks", and the first item is
  Set Track Color to Default. Each item has the attribute `color`, the color it gives or empty.
- **Colorizing single tracks** (p. 113): an Alt-click on the left area of a track in the track list, its color strip
  or its row left of its name, or on the header of the inspector's Basics section opens the same menu at the mouse as
  the Choose Track Color pane. Its color goes to that one track, also with events selected ("Colorize Tracks"); the
  inspector's is the track it shows, the first selected one, and the Alt-click doesn't close the section. An
  inspector in a window of its own has the pane too: its window's document gets a `#color-menu` of its own (#2026).
- **The color tool** (pp. 114-115, [tools.md](tools.md)): `button[tool=color]` in the toolbar's tools, the toolbox
  and the context menu's Tools (`tool.color`, no key). Its color is the display's, not the project's
  (`EventDisplay::toolColor`, the root's attribute `tool-color`): at first the color set's first, shown in the
  button's `.tool-color` strip, which `ui::ColorMenu` colors. A click on an event or part gives it that color
  (`event.set`), or the selection if the event is in it; Alt and a click takes the event's color, its own or else
  its track's (none for the default color); Ctrl/Cmd and a click selects the event and opens the menu there as the
  Choose Event Color pane. The mouse wheel over the button steps the color through the color set, around at its
  ends; a color outside the set steps to its first.
- **Project Colors Setup** (Project menu, the UI command `project.colorsSetup`, pp. 115–119):
  `resources/ui/project-colors.rml`, the color set as a list with swatches, a name field and the color picker
  ([widgets.md](widgets.md)) for the selected color, Insert Color, Duplicate Color, Remove Color (not the last one),
  Reset Color (the factory color in its place) and Reset to Factory Settings, on the Color Set tab. The Presets tab
  (p. 117) makes a new set in its place: Number of Basic Colors (8, 16, 24 or 32), Number of Color Tints (1, 2 or 4:
  the color, its Light tint, and a Dark and a Pale one for 4) and Sort Colors by (basic color: each color with its
  tints; color tint: all colors of a tint, then the next), with the new set's swatches under them. 16 basic colors
  are the factory set; another number spreads as many around the factory set's hues, mixing neighbours, with its grey
  last, and names a color after the nearer hue (" 2" for the second of a name). A change of these settings replaces
  the set being edited, which the Color Set tab then shows. Missing Current Project Colors (p. 118), under the new
  set, shows the colors of the project's set that the set being edited lacks, each with the attribute `color` and in
  `replacement` the position of the set's color replacing it: the color it was changed to in place on the Color Set
  tab (picker, Reset Color), else the color nearest to it (a color removed, or the set replaced by a preset; Insert
  and Duplicate add colors that replace none). The list follows the picker as it changes. The mouse over a missing
  color highlights its replacement (`.replacement`). Apply sends `project.set` `colors` and gives the tracks, events
  and parts in a missing color the one replacing it, one undo step (`history.transaction`, "Change project"); Cancel
  drops the changes. The Options tab (p. 118): Save Color Set as Default (`#colors-save-default`) saves the set being
  edited, not yet applied, in `editing.defaultColors` for new projects; Reset Color Set to Default
  (`#colors-reset-default`) puts that set, or the factory set while none is saved, in place of the set being edited;
  Select Colors by Name (`#colors-by-name`) shows `ui.selectColorsByName`, and Apply sets it (Cancel drops a change).
  The dialog's fixed text comes from the table (`projectColors.*`); the color names in its list are user data.
- **The MIDI editors' Event Colors** (pp. 1133-1136, 1269): the key, drum and in-place editors' toolbar button
  `#key-event-colors` opens a menu that sets the editor view's `eventColors` (`editor.set`, view state): `velocity`, the
  default, `pitch` and `channel`, each note in the color the user setting `ui.eventColors` gives its velocity's range (8
  ranges of 16 velocities each, 0-15 to 112-127, by default from cyan over violet to magenta, #3365), its pitch class
  (12, from C) or its MIDI channel (16); `part`, each note in its part's color, its own or else its track's;
  `gridMatch`, each note in the color `ui.eventColors` gives its grid position: the quantize grid's cell within its bar
  when the note starts on the grid (the grid counts from each bar's start, as quantize's does; 16 colors, around at the
  end), or the palette's last color when it starts off it, so that a chord's notes that don't start at the same grid
  position get different colors (p. 1133); `soundSlot`, in the color of the sound slot of its track's articulation map
  that it plays (`midi::soundSlots`, [articulation-maps.md](articulation-maps.md)); `voice`, in the color
  `ui.eventColors` gives the note's assigned voice, 0 soprano (the highest) to 3 bass (`note.set` `voice`, which
  `chord.assignVoices` gives the notes, p. 1342; a note without one keeps the style sheets' color); `scaleChords`, in
  the color `ui.eventColors` gives whether the note matches the chord event playing at its start, its scale, both or
  neither (4 colors), as the Scale Assistant's Use Chord Track takes the current chord and scale (pp. 1205-1207). There
  is no item for the style sheets' colors, as in the reference. Notes without such a color, selected notes and those of
  parts that aren't editable keep the style sheets' look; a selected note's is the text's color, which no default color
  of the velocities comes near (#3365). A colored note has the color as `background-color` and in its attribute `color`.
  The menu's Setup (disabled for Part and Sound Slot, p. 1134) opens the scheme's setup dialog,
  `resources/ui/event-colors.rml` (Velocity, Pitch, Channel, Grid, Voice or Chord and Scale Colors Setup, pp.
  1134-1136): a row per color with its swatch and what it is for, and the color picker for the selected one; OK sets
  `ui.eventColors`, which the editors follow at once, and Cancel drops the changes. Its fixed text, including the scheme
  titles and the rows' names and numbers, comes from the table (`eventColors.*`). The colors are the user's, not the
  project's.
- **The list editor's Event Colors** (pp. 1133-1134, 1249, 1255): its toolbar's `#list-event-colors` opens
  `#list-event-colors-menu` with the same schemes and Setup, on the same `eventColors` of its view, and colors the
  events in its event display (`.list-event`): Velocity and Pitch the notes, Channel every event with a channel (all
  but SysEx and directions), Part every event, Grid Match every event by its grid position in the bar or off the
  grid, Sound Slot the notes, Voice the notes by their assigned voice, Scale/Chords the notes by whether they match
  the chord event playing at their start, its scale, both or neither.
  Selected and muted events and those of parts that aren't editable keep the style sheets' look; a colored one has
  the color as `background-color` and in its attribute `color`.
- **Colorize Tracks and Channels** (pp. 1621-1622): user settings on the preferences' Track & Channel Colors page.
  Tracks (`ui.colorizeTracks`) tints the track list's rows of tracks that aren't folders in their tracks' colors, and
  Folder Tracks (`ui.colorizeFolderTracks`) the folders' rows, and both the inspector's name (`.inspector-header`) and
  Basics section, which holds the track's controls, while it shows such a track; Mixer Channels
  (`ui.colorizeMixerChannels`) tints the mixer's channel strips (`.mixer-channel`), also in the channel settings window.
  The tint is the color as the row's or strip's `background-color` with Color Strength (`ui.colorStrength`, 50 % at
  first) as its alpha, over what is behind it; rows and strips without a `#rrggbb` color, and busses, keep the theme's
  look. A tinted row has the class `colorized`, which keeps the themes' full-row folder look off it, so its color strip
  stays a bar. A selected strip shows the theme's selected look unless Show Color for Selected Channel
  (`ui.showSelectedChannelColor`) is on: then it keeps its color, stronger by Selection Brightness
  (`ui.selectionBrightness`, 50 % at first), the part of the way from the strength to opaque. All are off at first, so
  the look is the theme's. The channel name shows its track's color either way.
- **Styling.** The swatches and the color strip get `background-color` from code because the color is user data
  (CLAUDE.md, UI conventions); `tests/stylerules_tests.cpp` lists those files, and checks the documents' Lua too.

## Not yet

The key editor's Scale Assistant (the editor scale, pp. 1205-1207): Scale/Chords takes the current chord and scale
from the chord track (Use Chord Track) until it exists. Note voices on the key editor's info line after Assign Voices
to Notes (p. 1342): the voices are assigned and stored on the notes, shown only in the Voice event colors.

## Checks

- `tests/color_tests.cpp`: `editing.defaultColors` for `project.new` and for the project an engine starts with (with
  a Default bus preset), a bad color refused and empty for the factory
  set; `event.set` colors audio events and parts, also locked ones, null follows the track again,
  split pieces keep it, undo, bad colors and the empty string refused; the factory set, `project.set` `colors` with
  its event, undo and redo, and refused sets; every `editing.autoTrackColor` mode, `lastApplied` across `project.new`,
  a given color winning, and a folder's color with `editing.applyFolderColor`; Dissolve Part and Bounce MIDI keeping
  part colors, and the tracks Dissolve Part and Merge MIDI in Loop add colored as new tracks. In the app's project
  window: the track list's strip and the event lanes' colors following track and event colors; the color menu on
  selected tracks and events, both reset items and the undo step; the Choose Track Color pane from the strip, the row
  left of the name and the inspector's Basics header, for that one track, also of an inspector in a window of its
  own; the color tool's button, its strip and wheel, and its Ctrl-click pane coloring a part; the setup dialog's
  remove, duplicate, recolor, insert, rename, reset color, apply, reset to factory settings and cancel, and its
  options: Save Color Set as Default saving the edited set, which the next new project gets, Reset Color Set to
  Default taking it, and Select Colors by Name, swatches with tooltips without it and names with it, Cancel dropping
  and Apply setting it; its presets: 8 basic colors with unique names, tints in both sort orders, 128 colors, 16 in one
  tint as the factory set and 24 applied; the missing project colors of 8 basic colors, the mouse over one
  highlighting its replacement, and Apply replacing them in tracks and parts but not other colors, undone in one step;
  a color recolored in the picker listed as missing and replaced in its track by its new color; Tracks and Folder
  Tracks tinting the track list's rows at the color strength, following the track's color; both color setup dialogs
  having no untranslated text in pseudo mode.
- `tests/mixerwindow_tests.cpp`: Mixer Channels tinting strips at the color strength, not those without a color or
  busses, a selected strip in the theme's look or, with Show Color for Selected Channel, stronger by the Selection
  Brightness, and the tint following the track's color.
- `tests/keyeditor_tests.cpp`: `eventColors` as view state, Velocity at first, Grid Match and the others, refused
  values; `ui.eventColors`, its sizes and refused colors; `tests/keyeditor_ui_tests.cpp`: the Event Colors menu's
  Velocity, Pitch, Channel, Grid Match, Voice and Scale/Chords and Part, no Default, a selected note keeping its
  look, the drum and in-place
  editors' menus and the notes of a part that isn't editable keeping their look; the Channel, Pitch, Grid Match,
  Voice and Chord and Scale setup dialogs, OK keeping a recolored channel, grid position, pitch class or voice and
  Cancel dropping a change, Part and
  Sound Slot without Setup and Velocity with it again, and Grid Match coloring notes on the grid by their position
  in the bar and notes a tick off it in the palette's last color, so that two notes one tick apart differ; Voice
  coloring a note by its assigned voice, one without a voice uncolored; Scale/Chords coloring a note by whether it
  matches the chord event playing at its start, its scale, both or neither;
  `tests/timeformat_tests.cpp`: the grid counted from each bar's start as quantize's does, so a downbeat after a
  7/8 bar is on the grid; `tests/color_tests.cpp`: the list editor's menu, Velocity and
  Pitch coloring notes, Channel, Part and Grid Match controller events too, Voice and Scale/Chords the notes only,
  a selected event keeping its look, Setup
  disabled for Part and opening Channel Colors Setup, and a changed `ui.eventColors` followed at once;
  `tests/articulationmaps_ui_tests.cpp`: Sound Slot, a slot without a color, and the slot following a note's attributes.
- `tests/settings_tests.cpp`: a version 1 settings file whose `ui.eventColors` has the velocity, pitch and channel
  palettes only migrates with the user's colors kept and the default `gridMatch` palette added, a version 2 file
  without the `voice` and `scaleChords` palettes migrates the same way, and every earlier
  version's file in `tests/data/settings` still loads.
- `tests/midiedit_tests.cpp`: `note.set` `voice` -1 to 3, refused outside that.
- `tests/chordtrack_tests.cpp`: Assign Voices to Notes moving each note to the nearest pitch of the chord's voicing
  and assigning it that voicing's voice, soprano for the highest to bass for the lowest.
- `tests/eventediting_tests.cpp`: the color tool coloring an event and the selection, Alt taking an event's own
  color, its track's, or none from a track with the default color, the wheel's steps and Ctrl asking for the pane.
- `tests/canvas_tests.cpp`: an event with a color of its own is filled with it, outlined by `stroke-color`, or by
  the tinted color in `stroke-width` with `own-color-tint`, also without a `stroke-color`; a waveform in the tinted
  color, `event-inset` inside its padding.
  In the default theme selected events are lit over their tint, in their events' boxes.
- `tests/eventdisplay_tests.cpp`: audio events' waveforms are in their events' colors, or else their tracks'; an audio
  part's waveforms are in the part's color, its own or else its track's; with a track's lanes shown, an event's
  waveforms on the track and on its lane are in its color.
- `tests/theme_tests.cpp`: every theme tints own colors and insets events.
- `tests/uiapp_tests.cpp`: the golden image `event-colors.png` shows a colored audio event with its waveform and
  colored parts plain, selected and muted in the default theme.
- `tests/dawproject_tests.cpp`: track, event and part colors and the color set come back from the file, and the
  colors from project.xml alone.
