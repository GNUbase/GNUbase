# MIDI editors

The MIDI editors' common framework (#126, reference manual pp. 1132-1156): the editor in the project window's lower
zone and the editor window, which parts they show, the part active for editing, the part editing mode, the Visibility
tab, the global tracks and Keep Editor Contents. The key editor ([key-editor.md](key-editor.md), #127) and the list
editor ([list-editor.md](list-editor.md), #130) are the editors' contents for MIDI parts, the audio part editor
([audio-part-editor.md](audio-part-editor.md), #146) for audio parts; the drum editor ([drum-editor.md](drum-editor.md),
#129) is the key editor with a track's drum map.

## In the engine

`src/engine/document/editors.cpp` keeps a view per editor: `lower`, the lower zone's, and `window`, the editor
window's, and the in-place editors' `inPlace:<track>` ([in-place-editor.md](in-place-editor.md), #131). Views are view state like the event display's selection: they are no undo steps, don't make the project
modified and aren't saved, and a new or loaded project closes the editors.

| Command | What it does | Reference |
|---|---|---|
| `editor.get` | The view: `open`, `parts`, `activePart`, `activeTrack`, `editingMode`, `editable`, `keepContents`, `globalTracks`, `content` (`key`, `list` ([list-editor.md](list-editor.md)), `drum` ([drum-editor.md](drum-editor.md)), `pattern` ([pattern-editor.md](pattern-editor.md)) or `audioPart`), the key editor's selection and step and MIDI input ([key-editor.md](key-editor.md)), `controllerSelection`, the selected controller events of the list editor and the controller lanes ([controller-lanes.md](controller-lanes.md)), the audio part editor's `eventSelection` ([audio-part-editor.md](audio-part-editor.md)), `soloEditor` and `soloEditorMode` (below), `recordInEditor` (Record in Editor, [midi-recording.md](midi-recording.md)), `timeFormat`, the editor's ruler time format (below), and the Scale Assistant's settings, shared with the sample editor (`useEditorScale`, `scale`, `useChordTrack`, `chordTrackMode`, `showScaleNoteGuides`, `snapPitchEditing`) with `scaleSuggestions` ([pitch-editing.md](pitch-editing.md)) | |
| `editor.open` | Opens the editor with MIDI parts or audio parts, such as those selected in the project window; `activePart`, by default the first | pp. 692, 1189 |
| `editor.set` | Changes an open editor's parts and active part or track, and any editor's editing mode, Keep Editor Contents, global tracks, ruler time format and Scale Assistant settings | pp. 1142-1156 |
| `editor.close` | Closes it: no parts, Keep Editor Contents off | p. 1153 |

Each emits `editor.changed` with the view, and so does a change of the project that changes an open editor's parts,
takes a selected audio event of the audio part editor away, or closes it: an edit, an undo or redo that removes parts,
brings them back, adds them to an in-place editor's track or orders them anew (`track.move`, a part move), or removes a
selected audio event, or a new or loaded project (#625), for clients that follow events.

- **Parts** are in the track list's order and on each track by position, as Activate Part for Editing lists them
  (p. 1143). Parts that are removed leave the view, and come back with an undo; the active part then moves to the first
  one left.
- **Part editing mode** (pp. 1142-1143): `allParts`, `activePart` or `activeTrack`, the active part's track. `editable`
  lists the parts that selecting and editing reach, for the editors' contents to use.
- **Visibility** (pp. 1148-1152): `showTracks` shows every MIDI part of the tracks, of all tracks in a folder, and
  activates the last; `hideTracks` hides theirs; `exclusive` hides every other track first. At least one part stays
  shown, and a track without parts can't show, nor can a track hidden in the project window
  ([track-visibility.md](track-visibility.md)) or a track or folder that is locked or holds locked events or parts (p. 1151); a
  folder leaves out its hidden tracks. `activeTrack` activates a track's first part shown.
- **Global tracks** (pp. 1144-1146): the tempo, signature, chord, ruler, arranger, marker and transpose tracks the editor
  window shows above its events, in the track
  list's order. The lower zone's editor has none, as in the reference.
- **Ruler time format** (pp. 1132, 69, #2345): `timeFormat` is the editor's ruler time format: `project`, which follows
  the project's primary time format (`project.setTimeFormat`), or one of `barsBeats`, `seconds`, `timecode`, `samples`
  and `userFrames`. Each editor has its own, and closing it keeps it. The editor's ruler and the times it shows and
  takes, such as the list editor's columns and status line ([list-editor.md](list-editor.md)) and the key editor's info
  line ([key-editor.md](key-editor.md)), are in it. Fps (User) uses `transport.userFramesPerSecond`, which the editors
  and info lines follow as it changes.
- **Show Part Borders** (p. 1143, #2900): `showPartBorders` shows the active part's ends in the key, drum and list editors
  (below). On at first in the key and drum editors, which share it, and off in the list editor.
- **Scale Assistant** (#183, pp. 661, 672, 1201-1210, [pitch-editing.md](pitch-editing.md)): the editor views carry the
  Scale Assistant's settings, shared with the sample editor and with every MIDI editor: the editor scale, whether it or
  the chord track is the scale and the chord track mode, the note guides and snap pitch editing. `editor.get` adds
  `scaleSuggestions`, the scales that fit the selected notes or all notes of the editable parts. Changing any setting
  emits `scaleAssistant.changed` with them, and the sample editor's view follows; the settings are view state like the
  rest of a view.

- **Solo Editor** (pp. 693, 1191, #2901): while an editor is open with the view's `soloEditor` on, only its parts
  play, through their tracks and whatever they play into: all it shows (`soloEditorMode` `allParts`, Solo All Parts)
  or the editable ones (`editingMode`, Solo follows 'Part Editing Mode'). Other parts, also on the same track, and
  audio events are silent; a frozen track's file, which has all its parts in one, plays while one of them is soloed.
  It works for the key, drum and list contents, and for the audio part editor, whose solo alone leaves MIDI playing
  ([audio-part-editor.md](audio-part-editor.md)); the pattern editor has no such button and soloes nothing. Several
  editors solo their parts together. The views give `Project::soloParts`, which every render snapshot takes, so notes
  held as it goes on play to their own ends, as those of a part that is removed do. The tracks' solo states stay as
  they are, it is no undo step and the project stays as saved; renders in place and freezes don't follow it, mixdowns
  of every range and with every Effects choice do ([mixdown.md](mixdown.md), #3073). Closing the editor ends the solo.
- **Independent Track Loop** (pp. 700-701, 1142, #719): with the view's `trackLoop` on, the events that its parts have
  from `trackLoopStart` to `trackLoopEnd`, in project ticks, play again and again from the loop's start on, while the
  other parts, also on the same track, play as usual; what the parts have before the loop plays once, what they have
  after it doesn't play. A note's release phase ends with the loop, and a note that the loop's end cuts has none.
  It works for the key, drum and list contents (not yet for audio parts), stops with the button
  or the editor, and is view state as Solo Editor is: no undo step, the project stays as saved, renders in place and
  freezes don't follow it, mixdowns do. Turned on without a range, the loop takes the active part's. A start or an end
  given alone that passes the other moves it along; a loop is at least a sixty-fourth note long.
  The views give `Project::trackLoops`, and the render snapshot plays a looped part as `midi::playedLoop`
  (`src/engine/midi/trackloop.h`) unrolls it: its repeats up to the project's length (Project Setup), or the end of
  the project's cycle if that is later, but no further than the longest project, so the sequencer knows nothing of it.
  A note ends with the repeat it plays in, and each repeat starts with the controller values, directions and dynamics
  in effect where the loop starts, of those that change in it and that no event of the loop sets right there. SysEx
  and meta events have no value that stays in effect, so none from before the loop comes again. In cycle mode the loop
  starts anew where the cycle does (p. 1142): the transport gives the model the cycle (`ProjectModel::setCycle`) after
  each of its commands and when another project, tempo or sample rate moves the locators, which publishes a new
  snapshot while a loop plays. The repeats are marked (`RenderNote::repeated`), so that they don't move the project's
  end.
- **Repeat Loop** (`midi.repeatLoop`, p. 1123) makes the repeats real: it fills MIDI parts that end after the loop up
  with its events, in place of those after it, in one undo step. Pattern events stay as they are.

## In the UI

`ui::MidiEditor` (`src/ui/midieditor.h`) fills an element with a part of an editor, as one more client of the engine:
the editor itself, its Visibility tab or its Global Tracks section. Each follows `editor.changed` and the project, and
sends `editor.*` commands.

```
.midi-editor[editor=lower|window]   .empty without parts
  .toolbar.midi-editor-toolbar
    #editor-keep-contents           Keep Editor Contents; .checked while on
    #editor-editing-mode            Part Editing Mode, menu #editor-editing-mode-menu
    #editor-active-part             Activate Part for Editing: the active part's name, menu #editor-active-part-menu
                                    with its search field input.editor-part-search
    #editor-part-borders            Show Part Borders; .checked while on, .hidden in the audio part editor, which has a
                                    button of its own, and the pattern editor
    #editor-move                    Open in Separate Window, or in the window Open in Lower Zone (p. 1196)
  .editor-global-tracks             the window's: an .editor-global-track[track] per global track shown
  .key-editor                       the key editor (key-editor.md), with an .editor-part[part] per part: .active,
                                    .editable; a click activates it
  .list-editor                      instead, while the view's content is list: the list editor (list-editor.md)
  .key-editor.drum-editor           instead, while the view's content is drum: the drum editor (drum-editor.md)
  .pattern-editor                   instead, while the view's content is pattern: the pattern editor (pattern-editor.md)
.editor-visibility                  an .editor-visibility-track[track][level] per MIDI or instrument track or folder with
                                    them, level the folders around it; .active for the active track, .unavailable for
                                    one that can't show, .hidden inside a collapsed folder; .closed while the view
                                    isn't open
  .tree-indent                      on every row, sized from its level
  .tree-toggle                      on every row, shown as a folder's triangle; the folder's row is .parent, and
                                    .expanded while its tracks are listed
  button.editor-visibility-check    .checked while all its parts show, .partial while some do; disabled while it can't
                                    change what shows
  .editor-visibility-name           a click activates a shown track, or expands or collapses a folder, a double click
                                    shows it exclusively
.editor-global-tracks-section       button.editor-global-toggle[track] per global track, .checked while shown
                                    (the editor window's inspector only, p. 1144)
.editor-chord-editing               the inspector's Chord Editing section (key-editor.md): in the editor window's
                                    inspector, under Global Tracks, and in the project window's left zone's Editor
                                    tab (the panel lowerEditorInspector) for the lower zone's editor, where it is
                                    .empty while the lower zone shows no key editor (pp. 77, 1200; the drum
                                    editor's inspector has no Chord Editing, p. 1232)
```

- **Activate Part for Editing** lists the parts under their tracks' names (disabled items `.editor-menu-track`), the
  active one checked, with a search field (`input.editor-part-search`) that narrows the parts to those whose names
  contain the text in any case and hides track headings with no matching part (pp. 701, 1143). Activate Next Part and
  Activate Previous Part (`editor.activateNextPart` and `editor.activatePreviousPart`) cycle the shown parts, going
  round at the ends, in the focused editor; they have no default keys (p. 702).
- **Show Part Borders** (`ui::PartBorders`, `src/ui/partborders.h`): a flag with the active part's name at its start and
  one at its end (`.part-border[edge=start|end]`), at the top of the key and drum editors' note display and in the
  list editor's ruler, a line below each (`.part-border-line`) and the time outside them dimmed (`.part-outside`). The key
  and drum editors also gray out the other parts' notes ([key-editor.md](key-editor.md)). A drag
  of a flag resizes the part with `event.resize`, as the project window does, snapped as the editor's notes, one undo step
  when it is released; the flags of a locked part or track are `.locked` and take no drag. The editors show some room after the last
  part meanwhile, so that its end can be dragged to the right.
- **Visibility tab**: a click on the check shows or hides the track's parts, with Shift exclusively; on a rectangle it
  shows them all (p. 1151). The tracks in a folder are indented under it, and a click on the folder's name or its
  triangle collapses or expands it, in this tab only, without rebuilding the rows, so a double click on its name still
  shows it exclusively. An `editor.changed` updates the rows in place too while they list the same tracks with the
  same names, so a double click on a shown track's name, whose first click activated the track, still reaches the row
  it started on and shows the track exclusively (#2031). A folder counts the parts of a track hidden in the project window only while they show, as
  `showTracks` leaves them out, and isn't listed once none of its parts can show. A track that can't show
  (`editor.set`'s `showTracks` refuses it: hidden in the project window, or it or a track in the folder is locked or
  holds locked events or parts) is `.unavailable`: its check only hides what it still shows, and Shift or a double click do nothing.
  While the view isn't open, such as the project window's Visibility tab before the lower zone's editor opens, the tab
  is `.closed` and its checks are disabled, as `editor.set` couldn't change the parts.
- **Text from the string table** (#52). The toolbar's buttons and their tooltips, the Part Editing Mode menu's options,
  the Activate Part for Editing menu and its search field's placeholder, the Chord Editing section with the names of its
  chord types and voicings, the Global Tracks section and the in-place editor's multiple part controls take their text
  from the table (`midiEditor.*`, `inPlaceEditor.*` and `help.midiEditor.*`). Parts' and tracks' names, which the active
  part's button, both menus, the global tracks and the Visibility tab show, stay as the user wrote them: they sit in
  `data-i18n-user` spans or on elements marked so, which an audit of the text skips.
- **Windows and zones** (`app::AppUi`). The editor window (`resources/ui/editor.rml`, docking window `editorWindow`)
  opens and closes as the view `window` does, whichever client opens it; its left zone has the Visibility tab
  (`editorVisibility`) and the Inspector with the Global Tracks section (`editorInspector`). The view `lower` shows the
  project window's Editor panel in the lower zone, and the project window's Visibility tab has the lower zone editor's
  on its Editor page ([track-visibility.md](track-visibility.md)). The lower zone editor's inspector sections show in
  the project window's left zone's Editor tab (the panel `lowerEditorInspector`, pp. 77, 1200): the key editor's Chord
  Editing for now, empty while the lower zone shows no key editor, and no Global Tracks, which the lower zone editor
  doesn't have (p. 1144). The drum editor's inspector has no Chord Editing (p. 1232), so the tab is empty for it too.
  Closing the editor window, or hiding the lower zone while the Editor panel is docked there, closes the view, so Keep
  Editor Contents goes off (p. 1153); another tab of the lower zone in front of it doesn't. A new project closes both.
  Until the engine answers that `editor.close`, an `editor.changed` with the view open that was already on its way,
  for example from following the selection, doesn't open the window or show the lower zone again. The Editor tab is a
  fixed tab of the lower zone that shows the editor for the project window's selected parts (pp. 87-88, 1153, #625):
  in front while the view `lower` is closed, as when the user picks it from the tab bar, shows the lower zone with it
  in front or its view closes (Open in Separate Window, an `editor.close` from another client, a new project), it
  opens the view with them, and again whenever the selection changes; without a selection it stays empty. Return and a
  double click still open the editor where Double-click opens Editor in a Window says. The app asks the engine first,
  so that an `editor.open` on its way, such as the editor window's Open in Lower Zone, keeps its parts.
- **Project reads** (#625, #378). Each `ui::MidiEditor` (up to six: the lower zone's editor, both Visibility tabs, the
  editor window's editor and its inspector, the project window's Editor inspector) needs the project after every
  change, and so do the event display, the marker lines and the markers window; those that ask while the binding hands
  on the same answer or event share one `project.get` (`ui::ProjectReads`, which the binding has for its views,
  `EngineBinding::projectReads`). One that asks later while that read is out, or after a command that may change the
  project, gets the next read, which goes out once the first is answered.
- **Following the selection** (p. 1153): when the project window's selection changes, its MIDI parts, or else its
  audio parts, open in every open editor that doesn't keep its contents.
- **Commands**: `editor.openClose` (Mod+E and Return in the project window, Edit > Open/Close Editor, p. 1189) opens
  the selected MIDI parts, or else the selected audio parts in the audio part editor, where a double click opens them,
  or closes that editor when none is selected; with audio events but no parts selected it opens the first in the
  sample editor window ([sample-editor.md](sample-editor.md)), and without either it closes that too.
  `window.lowerZoneEditor` (Edit > Open Editor in Lower Zone) does the same for parts in the lower zone.
- **Where a double click opens them** (pp. 87, 1603): a double click on a MIDI part or an audio part in the project
  window and `editor.openClose` open it in the lower zone's editor, or in the editor window with the preference
  Double-click opens Editor in a Window (`editing.doubleClickOpensEditorIn`, Editors page,
  [preferences.md](preferences.md)). Opened in the lower zone, the editor brings its tab forward and takes the keyboard
  focus (p. 100), as with `window.lowerZoneEditor` ([docking.md](docking.md)). A double click on an audio event opens
  the sample editor window, which the lower zone doesn't have yet.
  The MIDI menu's `editor.openKey` (Open Key Editor, p. 1189), `editor.openDrum` (Open Drum Editor, p. 1221) and
  `editor.openList` (Open List Editor, p. 1243) open the selected MIDI parts in the editor window's key, drum or
  list editor (#719). From the editor window's own MIDI menu they show its parts in that editor, with the active part and
  the selection as they are (`editor.set` `content`, #2899). They are disabled without such parts.
- **Independent Track Loop** in the toolbar of the key, drum, list and audio part editor (not the in-place editor's):
  its `trackLoop` section is hidden until the toolbar's setup pane adds it (p. 1142). The button, and Loop Start Time
  and Loop End Time, show and take times in the editor's ruler format (`src/ui/trackloop.h`). In the ruler of the key,
  drum and list editor and in the audio part editor's a bar (`.ruler-track-loop`) shows the loop, Ctrl (Cmd) and a click
  there set its start and Alt (Opt) and a click its end, snapped, and the key and drum editors hide the project's
  locators while the loop is on (p. 1142); the key and drum editors' status line has its Track Loop Start and Track Loop
  End while it is on (pp. 1142, 1230, [key-editor.md](key-editor.md)), and the list editor's (p. 1250); the audio part
  editor's is in [audio-part-editor.md](audio-part-editor.md). MIDI > Repeat Loop (`editor.repeatLoop`) fills the active
  part up with the focused editor's loop, and is enabled while that is on in the key, drum and list editor; the audio
  part editor has no MIDI part for it.
- **Edit > Delete** in an editor removes what is selected in it (`MidiEditor::removeSelected`, #3004): notes, controller
  events, the list editor's events, the pattern editor's steps or the audio part editor's selected volume curve points,
  in the editor window from anywhere in it, never what the project window has selected. The audio part editor has no
  Delete for events, so the item is disabled there without selected curve points.
- **Its window comes to the front.** When the user opens parts in the editor window with any of these, or with Open in
  Separate Window, and the window is open already, it is raised with the keyboard focus, restored if it is minimized
  (`Shell::raise`, #2962). Following the project window's selection, or another client's `editor.open`, changes what it
  shows without raising it. The sample editor's window does the same ([sample-editor.md](sample-editor.md)).

`resources/styles/midieditor.rcss` lays the editors out; the themes color the states (`tools/skin/generate.py`), the
Visibility tab's checks with the check box skins.

## Not yet

The list editor's setup panes of the toolbar and the info line (p. 1575), which the other editors have
([docking.md](docking.md)); the event colors Voice and Scale/Chords, and the list editor's, the Part Editing
Mode's effect on a selection rectangle, the global tracks' events and
editing them, Find Tracks, track visibility configurations and agents, the Track Display and its settings, selecting
tracks in the Visibility tab, the preference Editor Content Follows Event Selection, Open Editor Commands open Editors
in a Window/in Lower Zone (p. 1603: the Audio and MIDI menus' open commands, such as Mod+E, which here is Open/Close
Editor), and saving the global track setup with the project.

## Checks

- Independent Track Loop: `tests/trackloop_tests.cpp` checks the view's range, what a looped part plays beside another
  part of its track, the project's end, the cycle, what each repeat starts with, the order of events at one position,
  release phases at the loop's end, Repeat Loop with its undo and Reset Quantize after it, and the audio part editor's
  loop of an audio part's events, their cuts, fades, crossfades, tempo changes and project end;
  `tests/listeditor_ui_tests.cpp` drives the button, the fields, the ruler, the status line and the menu,
  `tests/editortimeline_ui_tests.cpp` the key and drum editors' ruler with the loop's bar and the clicks that set it, and
  their status line with it in the editor window and the lower zone, where it gives way in a low one, and
  `tests/audioparteditor_ui_tests.cpp` the audio part editor's.
- Solo Editor: `tests/sequencing_tests.cpp` renders a song offline with it on and off, in both modes and for the key,
  drum and list editor, and switches it while notes are held; `tests/renderinplace_tests.cpp` with a frozen track;
  `tests/audioparteditor_tests.cpp` with audio and MIDI parts; `tests/midieditorkeys_ui_tests.cpp` presses the buttons.
- `tests/editors_tests.cpp`: an editor opened with parts of two tracks in the track list's order, each editor with its
  own view, parts refused that aren't parts, no undo step and no change of the project, closing that lets go of the
  parts and Keep Editor Contents; the active part and track and the editable parts in each editing mode; removed parts
  leaving and coming back with undo; showing, hiding and exclusively showing tracks and folders, the last track kept and
  tracks without parts, hidden tracks and tracks with locked parts refused; global tracks in the track list's order,
  refused for the lower zone and for other tracks, removed tracks leaving; a new project closing the editors;
  `editor.changed` for a removed part leaving, its undo, an in-place editor closing with its track and opening again
  with its undo, and a new project, and none for a change that leaves the parts.
- `tests/midieditor_tests.cpp` drives the app with `ui::Automation`: Open/Close Editor for three parts on two tracks
  opens the editor window with them in order, the Activate Part for Editing menu lists them under their tracks and
  activates one, the part editing mode marks the editable parts, a click activates a part; the Visibility tab's checks
  hide and show tracks, a double click shows one exclusively, also when its first click's `editor.changed` (the track
  activated) reaches the tab before the second click, a rectangle for a track not all of whose parts show; the Global
  Tracks section shows a marker track above the events; Open/Close Editor without a selection, closing the window, an
  engine client and a new project open and close it, and an `editor.changed` on its way after the user closed the window
  doesn't open it again. The Visibility tab indents a folder's tracks, folds them with a click on its name and on its
  triangle, shows a folder exclusively with a double click on its name, marks tracks with locked parts or hidden in the
  project window, whose checks only hide what shows, counts a hidden track's parts in its folder only while they show,
  and is closed in the project window while the lower zone's editor isn't open. The lower zone's editor opens for
  selected parts, follows the selection, stops following with Keep Editor Contents, moves to the window and back, and
  closes when the lower zone hides. The lower zone's Editor tab, picked from the tab bar, shows the selection; after an
  `editor.close` from another client and after Open in Separate Window it shows the selection again; without a selection
  it stays empty until there is one; behind the Mixer it stays closed; Open in Lower Zone keeps the editor window's
  parts; a new project leaves it empty (#625). Return and a double click on a part open it in the lower zone's editor,
  which takes the keyboard focus, Return an audio part too, and in the editor window with Double-click opens Editor in a
  Window, which leaves the focus in the main zone. A pseudo-mode audit of the toolbar, both menus with the search
  field's placeholder, the chord editing section with a recognized chord, the Global Tracks section and the Visibility
  tab's rows finds no untranslated text, and the parts' and tracks' names stay user data in the menus.
