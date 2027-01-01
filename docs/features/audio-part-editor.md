# Audio part editor

The audio part editor (#146, reference manual pp. 692-702): the editors' content for audio parts
([audio-parts.md](audio-parts.md)), in the editor window and the lower zone, as the key editor is for MIDI parts
([key-editor.md](key-editor.md)). It shows the parts' audio events on lanes with their waveforms, and edits them with
the toolbar's tools and the info line.

## In the engine

The audio part editor is a content of the editors' views (`src/engine/document/editors.cpp`,
[midi-editors.md](midi-editors.md)), so the framework's commands do for it what they do for the key editor: parts in the
track list's order, the active part, the part editing mode, Keep Editor Contents, the Visibility tab and the global
tracks. Like the rest of a view it is view state: no undo steps, not saved, and a new project closes the editors.

- **Parts.** `editor.open` takes MIDI parts or audio parts, not both. Audio parts open with `content` `audioPart`;
  MIDI parts open in the key editor or the list editor, and an editor that showed audio parts shows them in the key
  editor. `editor.set` refuses parts of the other kind and a content that doesn't fit its parts.
- **Visibility.** `showTracks` and `hideTracks` show and hide the audio parts of audio tracks (and of folders of them)
  while the editor shows audio parts, or a `content` `audioPart` given with them says it will.
- **Selection.** `eventSelection` in `editor.get`, `editor.set` and `editor.changed`: the selected audio events, of the
  editable parts. Removed events and those the part editing mode no longer reaches leave it (p. 702), which
  `editor.changed` announces; closing the editor clears it.
- `editor.input` takes no notes into audio parts, and `editor.set` refuses a `selection` or `controllerSelection` in
  them.

Edits are the `event.*` commands on the events in the parts ([parts-and-events.md](parts-and-events.md)); the events
keep their own positions on the track, and `lane` is the lane they are on (`event.set`). The lanes of the events in an
audio part are the part's own, not lanes of the track: the project window's Show Lanes doesn't count them
([comping.md](comping.md)), and an event moved onto another lane in the editor adds no lane to its track. Events to
Part and Dissolve Part keep the events' lane numbers: lanes of the track become the part's and back.

## In the UI

`ui::AudioPartEditor` (`src/ui/audioparteditor.h`) is the focus zone `audioPartEditor`, see Nudge and Snap below. It
fills the editor of a `ui::MidiEditor` while the view's content is `audioPart`, with the framework's toolbar above it
([midi-editors.md](midi-editors.md)). The Visibility tab lists audio tracks then, and the Activate Part for Editing menu
the audio parts. It shows the project and the view as `MidiEditor` hands them on and sends `event.*`, `audioEvent.set`,
`audition.*` and `editor.set`; several commands go in one `history.transaction`.

```
.audio-part-editor[tool=objectSelection|rangeSelection|draw|erase|split|glue|mute|zoom|comp|scrub|timeWarp|play]
  .toolbar.audio-part-editor-toolbar
    button.ape-tool[ape-tool]       the tools; .checked for the current one; the Time Warp button opens
                                    #ape-time-warp-menu-window or -lower with menuitem[ape-warp-mode=warpGrid|
                                    warpGridFollow|freeWarp]
    button.ape-combine-selection    Combine Selection Tools; .checked while on
    button.ape-colors               Select Color for Selected Events; disabled without an editable selection
    button.ape-info-toggle          Show/Hide Info; .checked while the info line shows
    button.ape-nudge-settings       the Nudge Settings menu
    button.ape-nudge-toggle         the points that show or hide the six nudge buttons
    button.ape-snap                 Snap On/Off; .checked while snap is on
    button.ape-snap-zero            Snap to Zero Crossing; .checked while it is on
    button.ape-snap-type            the Snap Type menu; shows the chosen snap type
    button.ape-grid-type            the Grid Type menu; shows the chosen grid type
    button.ape-part-borders-toggle  Show Part Borders; .checked while on
    .ape-quantize                   the Quantize section (ui::QuantizePanel, ids #ape-quantize-*)
    button[setting=trackLoop]       Independent Track Loop; .checked while the loop is on; its toolbar section
                                    (`section=trackLoop`) starts .hidden until the setup pane adds it (p. 1142)
    textdisplay[loop-field=trackLoopStart|trackLoopEnd]  Loop Start Time and Loop End Time
    button.ape-audition             Audition; .checked while its audition goes on
    button.ape-audition-loop        Audition Loop; .checked while on
    slider.ape-audition-volume      Audition Volume
    button.ape-auto-scroll          Auto-Scroll; .checked while on, .suspended while editing suspends it
    button.ape-auto-scroll-settings the arrow beside it, opening #ape-auto-scroll-menu-window or -lower with
                                    menuitem[auto-scroll=page|stationary|suspend]
    button.ape-zoom-presets         Horizontal Zoom Presets; opens #ape-zoom-presets-menu-window or -lower with
                                    menuitem[ape-zoom-preset] per preset, Zoom Full, Add... and Organize...
                                    (menuitem[ape-zoom-action=full|add|organize])
    button.ape-link-cursors         Link Project and Lower Zone Editor Cursors; .checked while on (lower zone only)
  .toolbar.ape-nudge-buttons        .hidden until the points show them; button.ape-nudge[ape-nudge]
  .info-line.ape-info               the first selected event: textdisplay[field=start|end|length|volume]; .empty
                                    without, .multiple with several selected; with a range its Range Start, Range End
                                    and Range Length in the same fields, the volume unavailable
  .editor-parts                     an .editor-part-row[track] per track, its .editor-part[part] at their time
  .ape-timeline
    ruler.ape-ruler[format][start][end]  the display's range in seconds, labelled in the chosen time format
    button.ape-ruler-format         the ruler's time format menu, also opened by a right click on the ruler
    .ape-part-borders > .ape-part-border[edge=start|end]  the active part's borders, over the ruler
    .ape-track-loop > .ruler-track-loop  the independent track loop's bar, over the ruler; .shown while it is on
                                    and in sight
  .ape-body                         scrolls vertically
    .ape-display
      .ape-lanes                    an .ape-lane[lane] per lane the events are on, and one more below
      .ape-events                   an .ape-event[part][event][color] per event (.selected, .muted, .inactive outside
                                    the part editing mode, .outside where its part hides it entirely)
      .ape-waveforms                a waveform per event (ui::EventWaveforms, peaks.md)
      .ape-range                    the range a range drag made; .shown while there is one
      fade-lines.ape-volume         the events' volume lines and curve points (volume-curves.md)
      .project-cursor               the project cursor; .off outside the stretch shown
      .ape-rectangle                the selection or mute rectangle; .shown while dragging
      .ape-event .ape-resize-handle[edge=start|end]  lower-corner resize hit regions
#ape-toolbox                      menu.toolbox with a menuitem[ape-tool] per tool, as icons with their titles
                                  (Scrub as text), [checked] for the current one; in the document, outside the editor
```

The display shows the shown parts' whole range at first and zooms and scrolls as the Zoom tool, the wheel and a drag in
the ruler say (below); each event shows what its part lets play of it, at its time on its lane, and an event of a clip
with real-time warping ([warp.md](warp.md)) at its played length (`playedLength`), its waveform drawn evenly over it. An
event moved out of its part, which the part hides entirely, shows whole and dimmed, like a muted one, and the display
reaches it, so that it can be selected and moved back. Code places the parts and the events in percent of the width and
the lanes and events at their lane, 48 dp each. While the project's snap is on (`snap.set`), moves, splits and resizes
snap by the project's snap settings, its snap type and its grid in use ([snap.md](snap.md)); with it off they go where
the mouse is.

A gesture (a move or an audition) follows the drag events of an RmlUi drag element: the editable events with the object
selection tool and the whole display with the comp, play, scrub and time warp tools (`drag: drag` in the style sheet, by
the `tool` attribute). Nothing else in the display is one, so that a finger pan scrolls it where a press starts no
gesture. The gesture's mouseup in the editor's whole document or the drag element's dragend ends it, so it ends wherever
the button goes up, also outside the window, with its effect there. A press anywhere in the document while one goes on,
whose end never came, ends it without its effect: a move moves nothing, an audition stops, and the events show where
they are again. A move keeps the press as a frame in the pressed event's clip, mapped through the clip's warp when it
plays warped, whose definition tempo `project.get` reports ([warp.md](warp.md)), and takes the event to where that point
is under the mouse, on the grid as it is now, and onto the lane under the mouse; the other selected events move by as
much. So the pressed point stays under the mouse on both axes whatever else changes during the drag: the display's range
(an event moved out of its part), the event itself (`event.move`, `event.set` with a `lane` or `event.resize` of its
start from MCP or Lua; normal sizing moves the event's start and leaves its content where it is), the content in the
event without its start (`event.resize` of its end with sizing that moves the contents, `audioEvent.set` with an
`offset`: the event goes along by as much, so that the content pressed stays under the mouse) and both together (a move
of the part, or its undo, which moves its events and the range; on a musical track a tempo change, which changes the
events' time and the display's scale): the display shows what it showed and the event goes where the mouse is, not that
much further. A command that moves the pressed event doesn't carry the move along, so the other selected events go back
by as much as it moved it. A split of the pressed event goes on with the piece before the cut, which keeps the event's
id, as if the pressed point were still in it. An event that plays another clip after a command (`audioEvent.set` with a
`clip`, or flattening it into a new file) keeps the press where it was in the event. A drag with Ctrl that ends over the
pressed event's own lane moves nothing and leaves the selection as it is: only a click with Ctrl adds the event or takes
it out. The other selected events go by as many lanes as the pressed one, none above lane 0. A press on an event whose
element still shows a move the editor hasn't shown the engine's answer to goes from where the element shows, in time and
lane, also when it ends before that answer: its preview and its own move start from there, and a drag with Ctrl keeps
the element's time. The mouse is read in the display's padding box, where RmlUi places the lanes and the events, so a
border a theme gives the display doesn't shift them. A press on an event's top pixel row, which at a scale whose pixels
aren't whole dp may read as the lane above, counts as on the lane the event shows on: a drag along that row leaves the
event there, with and without Ctrl. While a move drags, the events it moves show where it takes them, also after the
editor shows the project again (as when the selection of the press comes back, or after a change of snap, which shows at
once) and after the display is laid out again: a window that changes its size, a wheel scroll of the lanes and the
scrollbar that a new lane brings change which time and lane are under the mouse, and the move is worked out again then,
before the mouse moves; other changes of layout, as of a docking zone, wait for the mouse. The pressed event's element
stays when the events are drawn again during the drag, as when a command adds one to the part: RmlUi drops a drag
without a dragend when its element goes. A command that removes the pressed event, or takes its part out of the part
editing mode, ends the move without its effect. A click shows its selection at once, and a view that comes before the
engine has answered it, which may be older than it, leaves that selection as it is.

| Tool | Gesture | Reference |
|---|---|---|
| Object Selection | A click selects an event, Shift and a click adds or removes it, a click in the empty display deselects; a drag moves the selected events in time and onto other lanes; with Ctrl a drag moves them across lanes only (an event that isn't selected alone) and a click adds or removes the event; a double click opens the event in the sample editor ([sample-editor.md](sample-editor.md)) | pp. 694, 699 |
| Erase | A click deletes the event | p. 694 |
| Split | A click splits the event at the snapped position; on a selected event, every selected event there | p. 695 |
| Glue | A click glues the event to the one on its lane that continues it in the clip, as after a split; a click on an event that nothing continues does nothing, as the engine glues no other audio events in a part | |
| Mute | A click mutes or unmutes the event on release; a rectangle mutes the editable events it touches in one undo step, leaving their selection and already muted events as they are | pp. 695, 699, 277 |
| Play | Auditions the event's track (or the active part's) from the mouse until the release, up to the end of the event's part (or the active part) (`audition.start` with `end`, [audition.md](audition.md)) | pp. 695, 700 |
| Scrub | A drag scrubs the track (`audition.scrub`) | p. 701 |
| Range Selection | A drag makes the selection range from the snapped press to the snapped mouse across the lanes it passes, leaving no selection while it shows; a click makes a range of no length; another tool selects the editable events in it and ends the range | pp. 285-289, 699 |
| Draw | A click on an audio event adds a volume curve point, a drag moves one, and a Ctrl (Cmd) drag draws a curve in place of the points between its ends; each release sends `audioEvent.setVolumeCurve`, one undo step | pp. 399-400, 694 |
| Zoom | A click zooms the display in by 2 around it, with Alt (Opt) out, within the parts' range, a drag zooms to its rectangle's time and, with Zoom Tool Standard Mode: Horizontal Zooming Only off, its lanes' heights too; it shows at least a sixteenth note and keeps the stretch as the parts change | pp. 101, 699 |
| Comp | A click brings the take to the front; a drag on a lane comps the range in the pressed event's part (or the active part), snapped, showing it as `.ape-rectangle` while dragging | pp. 228-229, 695; the drag is Kuhbeat's own addition |
| Time Warp | Warp Grid: a drag makes the musical position pressed play where it is released, a click warps nothing; Warp Grid (musical events follow) follows; Free Warp: a drag on an event inserts a warp marker; the button's second click opens the modes | pp. 1465-1466, 695 |

- **Parts** (pp. 701-702): the Activate Part for Editing menu lists the shown parts under their tracks' names and
  activates one; its search field narrows them to those whose names contain the text in any case, hiding track
  headings with no matching part, and each opening shows every part again. Activate Next Part and Activate Previous
  Part (`editor.activateNextPart` and `editor.activatePreviousPart`) have no default keys; assigned keys cycle the
  shown parts in the menu's order, going round at the ends, in the editor window and the lower zone.
- **Toolbox** (p. 65). A right click in the part display opens `#ape-toolbox`, the toolbar's tools at the mouse, by the
  user setting `ui.toolboxOnRightClick` as in the event display ([tools.md](tools.md)): with it on, a right click
  without a modifier key; off, a right click with one. A click on a tool chooses it. The other right click opens nothing
  yet, as the audio part editor has no context menu: the display's `contextmenu` or `modifiercontextmenu` is empty. A
  right click doesn't change the selection.
- **Selection tools** (pp. 253, 285-289, 694, 699): the Range Selection tool's drag makes the range (`.ape-range`)
  across the lanes from the press to the mouse, snapped as moves are. While the range shows, no events are selected;
  choosing another tool selects the editable events on its lanes that it touches (the event at a click's range of no
  length) and ends the range, as Combine Selection Tools switched off does with the object selection tool. Combined,
  the object selection tool selects ranges in the upper half of a lane and events in its lower half, as in the
  project window. The tool keys (`1` to `9`, F9, F10 and Alt+Shift+1) choose the editor's tools and switch combining
  when the editor has the focus. The info line shows the range's Range Start, Range End and Range Length in the ruler's
  format, the volume field unavailable, and typing them adjusts the range (pp. 286-288): a start past the end or an
  end before the start is refused, and a length keeps the start. The nudge commands and the toolbar's buttons move the
  range without its contents (`edit.nudgeLeft`, `edit.nudgeRight`) or its start or end (`edit.nudgeStartLeft`, ...),
  stepped by the nudge grid and the start never past the end, and `edit.nudgeTopUp`, `edit.nudgeTopDown`,
  `edit.nudgeBottomUp` and `edit.nudgeBottomDown` take a lane in at the top or bottom or out, as long as one stays (pp.
  288-290). The selection range and its edits are this editor's own, like its zoom, and add no undo steps.
- **Draw** (pp. 399-400, 694): the Draw tool edits the volume curve of the audio event pressed (volume-curves.md): a
  click adds a point, a drag on a point moves it in time and volume inside the event, and a Ctrl (Cmd) drag draws a
  curve, replacing the points between its ends. A point pressed on an unselected event selects it first. The point's
  own volume is kept when the drag goes sideways or up beyond the line's top, as in the project window (#683). The
  volume lines and the waveforms follow the drag, and the release sends one `audioEvent.setVolumeCurve` when the
  curve changed, one undo step. A click on a point selects it in place of those selected before, and Shift and a click
  adds a point to them or takes it out again (p. 400); the volume line draws the selected points in `stroke-color`,
  Delete (`edit.delete`) removes them as one `audioEvent.setVolumeCurve` instead of the selected events, and Move Left
  and Right (`edit.nudgeLeft`, `edit.nudgeRight`) move them by a grid step at the first of them as events nudge, as
  one `audioEvent.setVolumeCurve`, stopping together where the first or last of them reaches the event's start or end
  and staying selected. A point moved is no longer selected, and the selected points go when their event leaves the
  selection. With the mouse between two points of a selected event at different volumes (a level line has nothing to
  bend), a square half as big as theirs shows half way between them on the line, the bend handle (p. 400): a drag on it
  changes the first point's `curve`, half the lane's height for half the bend, as one `audioEvent.setVolumeCurve` on
  release.
- **Comp** (p. 228, 695; the drag is Kuhbeat's own addition): a click with the Comp tool brings the take pressed to
  the front (`event.toFront`); a drag on a lane comps the range, its edges snapped, in the pressed event's audio part,
  or the active part when the press is on an empty lane (`event.comp` with the part): that part's takes split at the
  range's edges and the lane's take comes to the front, while the part stays whole. `.ape-rectangle` shows the range
  while dragging; Escape drops it.
- **Time Warp** (pp. 1465-1466, 695): the toolbar's Time Warp button and the toolbox choose the tool; a second click
  on the button opens its modes (`#ape-time-warp-menu-window` or `-lower`, and the root's `warp-mode`): Warp Grid,
  Warp Grid (musical events follow) and Free Warp, checked as chosen. In Warp Grid a drag sends `tempo.warp` on
  release from the snapped position pressed to the time released, with `follow` in the second mode; a click warps
  nothing, and the project needs tempo track mode. In Free Warp a drag on an audio event inserts a warp marker with
  `audioEvent.addWarpMarker` at the press that plays at the release. The commands `tool.comp` and `tool.timeWarp`
  have no default keys and choose the tools with the editor's focus.
- **Quantize** (p. 697): the toolbar's Quantize section is the project window's (`ui::QuantizePanel`,
  [audio-quantize.md](audio-quantize.md), ids `#ape-quantize-apply`, `-presets`, `-soft`, `-warp` and `-panel`): Apply
  Quantize, the Quantize Presets menu, Soft Quantize, Warp Quantize On/Off and Open Quantize Panel. Apply runs
  `edit.quantize` from the editor's zone, so it quantizes the editor's selected events, as the key and the Edit menu do.
- **Show Part Borders** (p. 695, `.ape-part-borders-toggle`; a setting of this editor, not saved): the editor gets
  `.part-borders`, the events of the parts other than the active one are grayed out (`.other-part`, dimmed like the
  events outside the part editing mode, and without their own colors), and the ruler shows the active part's start and
  end as `.ape-part-border[edge=start|end]`, each with the part's name, while they are in the shown range. While it is
  on, the range has room beyond the parts, a quarter of their length on each side and never before the project start,
  so that a border can be dragged to lengthen its part. A drag of one resizes the active part (p. 702), if the part
  editing mode reaches it and the part isn't locked: `event.resize` of the part with that `edge` and normal sizing, so
  that the events keep their time, snapped as a move is (to the selected events too, which stay), in one undo step. The
  border follows the mouse, no further than the part's other edge, and stays at the display's edge beyond it; Escape
  ends the drag without its effect. Over the markers the wheel and a right click do what they do on the ruler.
- **Info line** (p. 698): start, end and length in the ruler's time format, and the volume in dB. A start typed moves
  every selected event by as much as the first one's changes, an end or length resizes their ends, a volume changes
  theirs by as much. With a selection range it shows Range Start, Range End and Range Length instead and edits them
  (p. 286; see Selection tools). Show/Hide Info on the toolbar hides or shows the line without changing the
  selection. Its on/off status is independent in the editor window and the lower zone, and hidden fields still follow
  the selection.
- **Setup panes** (p. 1575, [docking.md](docking.md)): a right click on the toolbar or the info line opens its setup
  pane (`#ape-toolbar-setup-window` and `#ape-info-setup-window`, or `-lower` in the lower zone), which shows, hides and
  orders the sections, with presets, Show All and Reset All. The toolbar's (the set `audioPartEditorToolbar`) are Solo
  Editor, Auto-Scroll, Zoom Presets, Tool Buttons, Color, Nudge, Snap, Show Part Borders, Quantize, Track Loop and
  Audition; Track Loop starts hidden (p. 1142) so that the toolbar keeps two rows in small windows, and Show/Hide Info
  stays at its right end. The info line's (`audioPartEditorInfoLine`) are its fields.
- **Ruler** (p. 698): the display's time range, including events outside their parts, in the project's primary time
  format. The arrow at its right or a right click opens a menu for an independent format: Bars+Beats, Seconds, Timecode,
  Samples or fps (User). The info line shows and reads that format too (p. 69), and fps (User) in both uses the user
  setting `transport.userFramesPerSecond` (30 fps by default), which the editor follows as it changes. Each editor
  chooses its own format; unrelated project changes keep it. A change of the primary time format applies to both
  editors, also by Ctrl/Cmd and a choice in this menu (`project.setTimeFormat`). The shared ruler element supplies the
  labels from the project's tempo, signatures, start time, bar offset, sample rate and frame rates. Its time axis stays
  aligned with the lanes beside their scrollbar and after a window resize. These display choices add no undo steps.
- **Independent Track Loop** (pp. 697, 1142): the toolbar's `trackLoop` section's Loop button, Loop Start Time and
  Loop End Time, in the section its setup pane adds (hidden at first, p. 1142), show and take times in the editor's
  ruler format and are the view's `trackLoop`, `trackLoopStart` and `trackLoopEnd` (`editor.set`, `editor.get`,
  `editor.changed`, [midi-editors.md](midi-editors.md)): while the loop is on and the editor is open, the events of the
  parts it shows that lie from its start to its end play again and again up to the project's length, and start anew with
  each cycle of the project; events after the loop don't play. The repeats follow the tempo map in ticks, keep the
  part's cuts and the events' fades and crossfades (each crossfade pointing at the piece of its own repeat), and don't
  make the project longer. Turned on without a range it takes the active part's range. The ruler draws the loop as a bar
  along its upper edge (`.ruler-track-loop`, `.shown` while it is on and in sight) in a color of its own; Ctrl (Cmd) and
  a click in the ruler set its start and Alt (Opt) and a click its end, snapped as the display's positions are. It adds
  no undo step. Link Project and Lower Zone Editor Cursors turns off when the loop goes on and cannot be turned on while
  it is on (pp. 694, 697); MIDI > Repeat Loop stays disabled for this editor.
- **Zoom and scrolling** (pp. 101, 699), through `ui::TimelineZoom` as in the list editor: the display shows the parts'
  whole range at first and zooms and scrolls as the project window does. The Zoom tool zooms in by 2 around a click,
  with Alt (Opt) out; Ctrl (Cmd) and the wheel over the display or the ruler zoom around the mouse, 1.25 per line, Ctrl
  (Cmd) - Shift and the wheel zoom the lanes' heights by 1.25 per line, and Shift and the wheel scroll a tenth of what
  shows per line; a drag down in the ruler's lower half zooms in, up out, 2 per 40 dp, around where it started, which
  stays under the mouse as it goes across, so that a drag sideways scrolls. It shows at least a sixteenth note at the
  project tempo and at most the range of the parts and the events outside them, and stays within it as they change. Lane
  heights show at 48 dp times the vertical zoom, from a quarter to eight times. A zoom or scroll step only moves the
  parts, lanes and events and the waveforms, and sets the ruler; the elements stay. The zoom and scroll are each
  editor's own: no engine state, and the MCP UI tools reach them with the mouse. A rectangle dragged with the Zoom tool
  zooms to its time; with Zoom Tool Standard Mode: Horizontal Zooming Only off (`ui.zoomToolHorizontalOnly`, also from
  `settings.changed`), it zooms the lanes it spans to fill the body's height and scrolls them to the rectangle's top,
  also when they keep the height they have, in the same step (the click's zoom comes at the release; Escape drops the
  rectangle). **Zoom key commands and history** (pp. 101, 1573): while the focus is in the editor (its `audioPartEditor`
  focus zone), the Zoom category's `zoom.in` and `zoom.out` (H, G) zoom by 2 around the middle of what shows, as the
  editor has no cursor of its own, `zoom.inVertically` and `zoom.outVertically` (Shift+H, Shift+G) change the lanes'
  heights by 1.25, `zoom.full` (Shift+F) shows the parts' whole range, and `zoom.undo` and `zoom.redo` go through the
  zoom history, which is each editor's own like the zoom. Every zoom, horizontal or vertical, a rectangle that scrolls
  the lanes alone, and a drag in the ruler as a whole, is a step; other scrolling isn't, and a new zoom drops the steps
  that could be redone. The project window's zoom is left alone. **Zoom presets** (pp. 103-104): the toolbar's
  `.ape-zoom-presets` button opens `#ape-zoom-presets-menu-window` or `-lower`, with the presets of the user setting
  `ui.zoomPresets` shared with the project window (which the editor follows as `settings.changed` reports it), Zoom
  Full, Add... and Organize.... A preset stores the seconds the display shows and applies keeping its left edge; Add...
  asks for its name in `zoom-preset.rml` and saves the stretch shown with `zoom.savePreset`; Organize... lists them in
  `zoom-presets.rml` to rename and delete, and applies them together with `zoom.applyPresets`; a refusal shows why in
  `#ape-refused` and reads the presets again. The dialogs load from the folder of the editor's document, as the project
  window's do.
- **Project cursor and Auto-Scroll** (pp. 316-317, 693-694): a line over the part display at the project cursor, or
  while playing at the playback position. While Auto-Scroll is on, it keeps the cursor in view during playback, as far
  as the shown range goes: Page Scroll turns the page to the cursor when it leaves the shown stretch, Stationary Cursor
  keeps it in the middle. With Suspend Auto-Scroll when Editing, a press in the part display while playing suspends it
  until playback stops or a click on the button. `F` (`view.autoScroll`) switches it in the focused editor. The key,
  drum and audio part editors share their state, apart from the project window's, in the user setting
  `ui.editorAutoScroll`, so it is the same after GNUbase starts again.
- **Link Project and Lower Zone Editor Cursors** (p. 89): the lower zone's audio part editor has the button
  `.ape-link-cursors` (the editor window has none) and the Edit command `edit.linkProjectCursors`, without a default
  key. Turning it on shows the project window's stretch in the editor, and a zoom or scroll in either then moves the
  other's view, as far as the editor's parts go; the project window's view stays where the user put it when the editor
  shows another part, or a part is moved or lengthened, and the editor takes the project window's stretch instead. The
  ruler's time format stays the editor's own. It adds no undo step.
- **Solo Editor** (p. 693): the toolbar's Solo Editor button and Solo Editor Mode menu are the view's `soloEditor`
  and `soloEditorMode` (`editor.set`, `editor.get`, `editor.changed`): Solo All Parts (`allParts`) or Solo follows
  'Part Editing Mode' (`editingMode`). While an audio part editor is open with it on, of the audio tracks only the
  events of its parts (all it shows, or the editable ones) play, in the project's playback and in the renders that
  take what plays (mixdowns of every range and with every Effects choice, [mixdown.md](mixdown.md), #3073): the render
  snapshot's playlists leave out the others (`Project::soloParts`, as Solo Instrument does for notes,
  [drum-editor.md](drum-editor.md)), also those of the same track that aren't in the editor. Freezes and renders in
  place (`track.freeze`, `track.renderInPlace`) don't follow it, as they don't follow channel solo: they compile the
  project without it ([render-in-place.md](render-in-place.md)). Several editors solo their parts together. It changes
  what plays, not the project: no undo step, and the project stays as saved.
  MIDI tracks and instruments play as before, unless a MIDI editor soloes its parts too, and that editor's solo alone
  silences every audio event ([midi-editors.md](midi-editors.md)).
- **Audition Volume** (p. 694): the slider next to the Audition button, -40 to 0 dB, is the `level` that the Audition
  button's and the play tool's `audition.start` pass (none at 0 dB) from the next audition on, not one that plays: the
  engine can't change the level of a playing audition.
- **Audition Loop** (pp. 694, 700): with `.ape-audition-loop` on (a setting of this editor, not saved), the Audition
  button's `audition.start` passes `loop`, so that its section plays over and over until a second click. It counts
  from the next audition on, and the play tool doesn't follow it.
- **Nudge** (pp. 695-696): Nudge Settings opens the project's nudge grid menu: Link to Grid (the default), Link to
  Primary Time Format, or a time format and step of its own. Choosing a time format disables both links. Choosing a step
  with Link to Grid changes the snap grid; otherwise it changes that format's nudge step (`nudge.set`,
  [snap.md](snap.md)). The points beside Nudge Settings show or hide Nudge Start Left and Right, Move Left and Right and
  Nudge End Left and Right. They move or resize the selected editable events by one step, with snap on or off, in one
  undo step. Musical steps stay in ticks across tempo changes, and Move Left stops the selection at the project start.
  The buttons are disabled without an editable selection. Settings follow changes from MCP, Lua or the other editor and
  add no undo step; successive local choices stay shown while their commands are unanswered. An editor that the window
  switches to after a `nudge.set` or `snap.set` takes the settings from the project the window reads again then; a
  project read before the last `nudge.changed` or `snap.changed` doesn't take them back.
- **Nudge keys** (p. 1567): the Nudge category's Nudge Left and Right, Nudge Start Left and Right and Nudge End Left
  and Right (`edit.nudgeLeft`, ...) with their keys, and Snap On/Off (J), work with the focus in the editor, which is
  the focus zone `audioPartEditor` ([key-commands.md](key-commands.md)). The nudge commands then act on the editor's
  selected editable events as the buttons do, and do nothing without one: they never reach what the project window has
  selected. The keys the user gives these commands count there too, in the editor window and in the lower zone.
  Commands bound everywhere that look for something to act on, such as Quantize, look past this zone to the zone around
  it (`AppUi::quantizeTarget`).
- **Quantizing** (pp. 367-369, 697): Quantize (Q), Reset Quantize and Create Groove Quantize Preset with the focus in
  the editor, or from the Edit menu while it has the focus, act on the editor's selected events (`quantize.apply`,
  `quantize.reset`, [audio-quantize.md](audio-quantize.md)), never on the audio parts the project window has selected
  around it, and are disabled without a selected event. The quantize panel, with no zone, takes an open editor's
  selected events before the project window's selection, as it does selected notes, the lower zone's editor only while
  its tab shows. Its audio sections (Hitpoint Tracks, cutting positions, Slice, Create Warp Markers, Crossfade, Nudge
  Crossfade and the two Reset buttons) act on an open audio part editor's selected events when it has any, as the
  project window's selection otherwise; after Slice, every slice is selected in the editor. The toolbar's own Quantize
  section is the editor's, above.
- **Snap** (pp. 62, 105, 696-697): Snap On/Off and Snap to Zero Crossing on the toolbar are the project's snap switches
  (`snap.set` with `on` and `zeroCrossing`, [snap.md](snap.md)), shown as icons like the project window's: they follow
  the project, also when MCP, Lua or the other windows change it. Snap Type and Grid Type are menus of the project's
  snap settings too: Snap Type lists the snap types and Grid Type the grid types of the editor's ruler format
  (musical for Bars+Beats, time-based for Seconds; p. 697), filled from the engine's table (`engine::gridTypes`) and
  rebuilt when the ruler format changes, the chosen one checked and shown on its button, also when it is not in the
  menu. Picking one sends `snap.set` with the type, or the grid type with the ruler's format; both menus follow
  `snap.changed` from MCP, Lua or the other windows and add no undo step. The display's moves, splits and resizes snap
  by the project's snap settings: grid relative keeps the distance to the grid, events magnets the other events' edges
  and snap points, and the cursor attracts when near, as `snap.position` does; with Snap Type Shuffle, which trades
  places with neighbouring events in the project window, they go unsnapped. Splits and the mouse's and the nudge
  buttons' resizes (and the previews of those) send `zeroCrossing` while it is on: the cut or the edge goes to the
  nearest crossing of the audio, as in the project window.
- **Audition** (pp. 700-701): the toolbar's Audition button plays the selection range when there is one (`.ape-range`
  with a length), on the tracks of the events on its lanes; without a range it plays the section from the first to
  the last selected event on every track that has a selected event (`audition.start` with `tracks`; with one track,
  `track`); with neither it plays the active part's track from the project cursor to the part's end, and nothing when
  the cursor is past it ([audition.md](audition.md)). The button stays `.checked` until a second click stops it
  (`audition.stop`), another audition replaces it (the play tool's, or one of another track, a media file or a clip:
  `audition.changed` names it) or the section has played: the engine then ends the audition and announces
  `audition.changed` with the mode `off`, so the next click plays it again. Closing the editor stops it.
- **Mouse resizing** (p. 699, reference manual p. 265): the Object Selection tool resizes an editable event from either
  lower corner. Its upper edge and centre still move it. A click on the active tool opens Normal Sizing and Sizing Moves
  Contents; the window and lower-zone editor keep separate choices. The selected editable events resize together, or a
  corner press selects its event alone first. Snap uses the project's snap settings; with snap off the edge follows the
  pointer. The engine's `event.previewResize` supplies the boxes and waveform content while dragging, including clip
  limits, without changing audio or history. Requests coalesce to the latest pointer position and are asked again after
  project changes; obsolete replies cannot revive a cancelled gesture. Release sends one `event.resize`, and the preview
  remains until the project changes. Escape, a replacement press after a lost release, removing the pressed event or
  leaving its editable parts cancels it. Corners are hidden on locked or inactive events, where the part clips the edge,
  and when an event is too narrow for separate edges. The sizing choice also applies to the nudge resize buttons;
  time-stretch sizing is not implemented.
- **Rectangles** (p. 699, the Project window's selection and mute operations): a drag from an empty spot with Object
  Selection selects every editable event whose visible box it touches. Shift or Ctrl/Cmd adds to the selection at the
  press, including events already selected. Locked and muted events remain selectable. A plain empty press deselects as
  before; a click or movement below the drag threshold creates no rectangle. Selection does not snap and adds no undo
  step. Mute starts a rectangle from an empty spot or an editable event; a click toggles that event on release, and a
  drag mutes the touched editable events with one `event.set`, without changing the selection. The rectangle is clipped
  to the lanes' visible client area, also over the toolbar; hidden portions beyond a part border are not event boxes.
  Its press stays at its time and lane position through renders, window resizing and wheel scrolling. Release uses the
  current event boxes and editing mode, including external changes during the drag. Escape, a replacement press after a
  lost release, leaving the window or choosing another tool cancels it. Finger panning scrolls the lanes and cancels the
  rectangle. Both editors have independent selections and gestures.
- **Event colors** (pp. 697, 699 and reference manual pp. 114-115): Select Color for Selected Events opens the project's
  color set through `ui::ColorMenu`. It offers swatches with named tooltips or a named list according to
  `ui.selectColorsByName`, and follows that preference and changes to the project's palette. A color goes to the
  currently selected editable events, including locked ones, with one `event.set` and undo step. Set Event Color to
  Track clears their overrides so that later track color changes apply again. An event shows its own color or its
  track's when it has no override; the effective color is also its `color` attribute. Selected, muted, inactive and
  entirely out-of-part events keep the theme's highlighting and dimmed look, retaining their color data. The button is
  disabled without an editable selection; it never falls back to changing project-window tracks or parts. The editor
  window and lower zone have separate menus and selections. Palettes are removed with their editor content.
- **Opening it** (p. 692): a double click on an audio part in the project window and Open/Close Editor (Mod+E,
  Return) with audio parts but no MIDI parts selected open it in the lower zone, or in the editor window with the
  preference Double-click opens Editor in a Window (p. 1603, [midi-editors.md](midi-editors.md)); the Audio menu's Open
  Audio Part Editor (`audio.openPartEditor`) opens it in the editor window, Open Editor in Lower Zone in the lower zone.
  Open editors that follow the project window's selection take its MIDI parts, or else its audio parts.

`resources/styles/audioparteditor.rcss` lays it out; the themes color it (`tools/skin/generate.py`).

## Not yet

The Audition Volume slider changing the level of an audition that plays (it changes the next one; the engine can't
change a playing audition's level). Solo Editor following the editor's focus (p. 1222; it soloes while it is on); the
Line and Color tools (their commands are disabled in this editor); double-clicking an event or a gap to select its
range (p. 285); the range's volume handle and the edit commands that edit the range's contents (Delete, Cut, Copy,
Paste, the Time commands, Split, Crop, Mute and Unmute, pp. 287-294), and Top Track and Bottom Track on its info line
(p. 288); the Draw tool's rectangle and the volume curve editor's smart controls; the quantize panel's Open Crossfade
Editor acting on the editor's selected events (it opens the crossfade of the project window's selection instead); the
toolbar's context menu and the part display's context menu (the manual describes neither); Track Height Presets (the
project window has none either). The waveforms follow a change of the window's size, not yet one of the lower zone's.

## Checks

- `tests/audioparteditor_tests.cpp`: Solo Editor playing only the events of the editor's parts (all of them, or those
  of the editing mode), several editors together, a removed part and its undo, a closed editor, off, the project
  staying as saved; audio parts opening in the audio part editor in the track list's order, parts
  and contents of the other kind refused, MIDI parts going back to the key editor, the Visibility tab's audio tracks,
  removed parts leaving and coming back with undo; the selected audio events of the editable parts, refused outside
  them, leaving with the part editing mode and with removed events, no undo step, cleared by closing; notes and
  controller events of audio parts refused, and `showTracks` showing the parts of a `content` given with it; Events
  to Part and Dissolve Part keeping the events' lanes.
- `tests/audioparteditor_ui_tests.cpp` drives the app with `ui::Automation`: the toolbar's Quantize section applying
  quantize to the selected event only, choosing a preset, switching Soft Quantize and Warp Quantize and opening the
  panel; Show Part Borders graying out the other parts' events, placing the borders at the active part's start and end
  with its name, hiding a border outside the stretch shown, following the active part and switching off; dragging a
  border to shorten and to lengthen the part, snapped and with undo, the border stopping at the part's other edge,
  Escape, a locked part, and the wheel and a right click over a border; the Solo
  Editor button and its mode menu
  following the engine, Audition Loop passing `loop` until it is switched off, the Audition Volume slider's `level` on
  the Audition button and the play tool, the zoom tool's rectangle and Escape dropping it; Open Audio Part
  Editor with an audio part selected, the events at their time and lane, the extra lane, a waveform each, the part row and the Visibility tab's
  audio track; opening it again and the lower zone showing the editor; following the project window's selection,
  and not with Keep Editor Contents; the object selection tool selecting (the info line's start, end and length),
  deselecting, moving on the grid, onto another lane (which adds no lane to the track in the project window), across
  lanes only with Ctrl, Ctrl and a click, and a double click opening the sample editor; a Ctrl drag of an event that
  isn't selected showing and moving only it; moves and splits off the grid with snap off; the split, glue (nothing for
  an event that nothing continues), mute and erase tools with undo; the play tool auditioning up to the part's end and
  the scrub tool; typing a start and a volume on the info line; a move and an audition released over the window's
  toolbar and outside the window, and a press ending a gesture whose mouseup never came; the play tool from an empty
  spot and after a part's end; an event out of its part shown, selected and moved back; a finger pan over an empty spot
  and over an event outside the part editing mode scrolling the lanes; a render during a move keeping it shown, with a
  change of snap at once; a move going on when a command adds an event to the part during the drag, released outside the
  window, with its pressed point under the mouse when the display's range changes (its end, its start), when a command
  moves its event off the grid, resizes its start (normal sizing and sizing that moves the contents), splits it or gives
  it another clip, when the part moves with its events (a command, an undo) and when the tempo changes on a musical
  track, and after a wheel scroll of the lanes during a move and during a Ctrl drag, a new lane's scrollbar and a window
  that changes its size; a resize of the end with the contents and a new offset keeping the pressed content under the
  mouse, a new clip at another sample rate; the other selected events going back by what a command moves the pressed
  one; a move and a Ctrl drag going on with their event's new lane, on the lane under the mouse, the other selected
  events by as many lanes and not above lane 0, the Ctrl drag's element in order and the selection as it was, and a
  Ctrl drag along its event's lane moving nothing and selecting nothing; a move and a Ctrl drag pressed on their event's
  top or bottom row keeping its lane, at scale 1 and at 1.2 on a lane whose top row reads as the lane above; a press on
  an event before the editor shows its last move going from where it shows, also a move and a Ctrl drag released
  while the engine still holds that move; a border on the display; a move ending without its effect when its event is
  removed or leaves the part editing mode, and a Ctrl drag of an event that isn't selected moving nothing when its part
  leaves the part editing mode; a view the engine answered before a click leaving the click's selection, and a selection
  from the engine showing once the click's is answered.
- `tests/eventediting_tests.cpp`: a double click on an audio part opens it in the audio part editor.
- `tests/playback_tests.cpp`: the looped audition behind Audition Loop ([audition.md](audition.md)), and a cycle
  shorter than the cue thread's slack playing on without dropouts.
- `tests/audioparteditor_ui_tests.cpp`: events of clips with real-time warping shown at their played length, with their
  waveforms over it, and a move of a warped event keeping its pressed point under the mouse when a normal-sizing resize
  of its start changes it during the drag, and two events of one musical-mode clip at different tempos keeping their
  pressed content under the mouse through its definition tempo.
- `tests/audioparteditor_ui_tests.cpp` also checks the ruler's range after an event leaves its part, undo and a move of
  the part; alignment beside a scrollbar, after a window resize and when the scrollbar goes; following the primary
  format, choosing each independent format and retaining it across unrelated project answers; showing and reading
  info-line times in the chosen format, with relative edits of several events and undo, and user frames at the user
  frame rate setting; a right click on the ruler and Ctrl/Cmd choosing the primary format; hiding and showing the info
  line, retaining selection and updating hidden fields; independent info-line visibility and ruler formats in the editor
  window and the lower zone.

- `tests/audioparteditor_ui_tests.cpp` also checks revealing the six nudge buttons, disabling them without an editable
  selection, each button with snap off and undo, independent sample steps, settings changed through the engine, both
  links and changing the linked snap grid, musical steps across a tempo change and a left move stopping at the project
  start, successive settings choices while the engine is held, and the nudge and snap settings changed while the
  window showed the key editor.

- `tests/audioparteditor_ui_tests.cpp` checks mouse resizing at 1024 by 600 and 1024 by 684, both edges and sizing
  modes, live previews without undo steps, snap off, multi-selection and clip limits, undo, Escape and lost-release
  cancellation, external moves and removal during a drag, coalescing held preview requests and rejecting cancelled
  replies, waveform spans drawn before canvas checks, hidden corners for locked, narrow, inactive and clipped events,
  lower-zone sizing independent of the editor window, and nudge resize buttons using the chosen sizing mode.

- `tests/audioparteditor_ui_tests.cpp` checks selection and mute rectangles in both directions and small windows, no
  edits before release, Shift/Ctrl/Cmd addition, empty clicks and the drag threshold, part editing modes, cancellation
  and lost releases, external splits and moves, one-step mute and undo, already muted events, deferred mute clicks,
  empty and inactive rectangles, independent lower-zone selection, part-clipped boxes, locked and muted selection,
  release over the toolbar, window resizing, wheel scrolling and touch panning.

- `tests/audioparteditor_ui_tests.cpp` checks the color toolbar at small window sizes, disabling it without an editable
  selection, coloring one or several events (including locked ones), undo/redo, track color inheritance, overrides and
  reset, selection/mute/inactive theme priority, named and swatch palettes with escaped names and live preference
  changes, replacing the open project's palette, a selection leaving the editing mode while the palette is open,
  independent lower-zone/window selection and coexistence with the project-window palette, and removing/recreating the
  palette when the lower zone changes content. `tests/color_tests.cpp` checks the shared color menu's project-window
  behavior; `tests/stylerules_tests.cpp` allows only user-data background colors in the audio part editor.

- `tests/audioparteditor_ui_tests.cpp` checks the zoom key commands (H, G, Shift+F) and the zoom history through undo
  and redo, a ruler drag as one step, Shift and the wheel scrolling without a step, and a new zoom dropping the redo
  steps; it checks the ruler's stretch with the Zoom tool zooming in by 2 around a click and with Alt out, no further
  than the parts' range, Ctrl and the wheel zooming around the mouse, Shift and the wheel scrolling as far as the parts'
  end, the plain wheel leaving it, the same over the ruler, a drag in the ruler's lower half zooming in and out around
  where it started and one in its upper half not, zooming in at the least stretch keeping it in place, the stretch
  keeping its length inside the parts as they shorten and the whole range following them as they grow, and tools working
  in the stretch shown. It also checks the lanes' vertical zoom with Ctrl (Cmd) - Shift and the wheel, Shift+H and
  Shift+G, at its limits, through undo and redo; with Zoom Tool Standard Mode: Horizontal Zooming Only off, the Zoom
  tool's rectangle zooming the time axis and the lanes in one step, scrolled to its top, also at eight times when the
  lanes keep their height and with undo going back, and with it on the lanes staying as they are; and the zoom presets
  menu's Add, passing Escape, applying, Zoom Full, Organize, presets changed from another client, a refused Organize
  showing why in the editor window and the lower zone, and the dialogs cancelled with Escape.

- `tests/audioparteditor_ui_tests.cpp`: the setup panes of the toolbar and the info line hiding a section each, also
  with an event selected, and Reset All.

- `tests/audioparteditor_ui_tests.cpp`: the project cursor over the part display following the transport and staying at
  its time through zoom and scroll, hidden outside the stretch shown; Auto-Scroll off, Page Scroll turned by F with the
  focus in the editor (not the project window's), Stationary Cursor, Suspend Auto-Scroll when Editing with a press in
  the display, a click on the button resuming it and stopping playback clearing it, the menu checked states, and the
  editor following and saving `ui.editorAutoScroll`.
- `tests/audioparteditor_ui_tests.cpp`: Link Project and Lower Zone Editor Cursors in the lower zone's audio part
  editor, the project window's stretch shown in it, a zoom and a scroll in either moving the other, and no button in the
  editor window; and with the link on, selecting another part and moving and lengthening the shown part leave the
  project window's start and visible length alone while the editor shows the project window's stretch as far as its part
  allows.

- `tests/audioparteditor_ui_tests.cpp`: the toolbox on a right click in the part display, by the setting and modifiers,
  choosing a tool without changing the selection.

- `tests/audioparteditor_ui_tests.cpp`: the Activate Part for Editing menu's search field narrows the parts by name in
  any case, hides track headings with no matching part and shows every part when the menu opens again; choosing a
  filtered part activates it; `editor.activateNextPart` and `editor.activatePreviousPart` are listed without default
  keys, and with keys assigned cycle the parts in the menu's order, going round at the ends, in the editor window and
  the lower zone.

- `tests/audioparteditor_ui_tests.cpp`: the Snap button switching snap off and on and following `snap.set`, J with the
focus in the editor; the Snap Type and Grid Type menus setting `snap.set`, a move following the chosen grid, and both
  buttons and menus following `snap.changed` from MCP; Snap to Zero Crossing sending `zeroCrossing` with a split and a
  nudge resize, which then land on the sine's crossings; the Audition button's section of the selected events, from
  the cursor to the part's end without a selection and on two tracks with events selected on both, its second click, the
  button unchecking itself when the section has played, the play tool and an audition of another track replacing it,
  and the editor closing it; the nudge keys moving and resizing the selected events, and nothing without
  a selection, in the editor window and the lower zone; keys the user gives the nudge commands in both.

- `tests/audioparteditor_ui_tests.cpp`: Quantize and Reset Quantize from the editor window's zone moving only the
  selected events to the grid and back in one undo step each, the lower zone's Q sending the selected event, never the
  project window's part, and nothing without a selection; Create Groove Quantize Preset asking for the selected event
  and disabled without one; Quantize from no zone taking the editor's selected event before the project window's part.
- `tests/audioparteditor_ui_tests.cpp`: the Range Selection tool's drag making the range in the snapped range and its
  band over the lanes, no selection while it shows and the nudge commands changing no event, a click's range of no
  length, another tool selecting the events in the range and ending it, the selection tools combined in a lane's upper
  and lower halves, and the tool keys; the Audition button playing a range; Line and Color disabled; the Draw tool
  adding and moving a volume curve point, keeping its own volume when dragged sideways above the lane's top, and drawing
  a curve with Ctrl, with the engine's curve and one undo step each.
- `tests/audioparteditor_ui_tests.cpp`: the Comp tool bringing a take to the front on a click, comping a range in
  the part drawn as the rectangle, splitting its takes, leaving the part whole, one undo step, Escape dropping a
  drag, and its tool command; the Time Warp tool's modes menu and checked states, Warp Grid and Warp Grid (musical
  events follow) warping the grid and a click warping nothing, Free Warp adding a warp marker to the event's clip,
  undo, and its tool command.
- `tests/audioparteditor_ui_tests.cpp` audits the toolbar with its tools and nudge buttons, the info line, both setup
  panes and the nudge settings, sizing, solo, warp, snap type, grid type, ruler format and toolbox menus in pseudo mode
  (docs/features/localization.md).
- `tests/audioparteditor_ui_tests.cpp`: Independent Track Loop from the toolbar button its setup pane adds (hidden at
  first), taking the active part's range, its bar in the ruler spanning the stretch shown, its start and end in the
  ruler's format and typed there, Ctrl (Cmd) and Alt (Opt) clicks in the ruler setting them, turned off again, Repeat
  Loop disabled, and Link Project and Lower Zone Editor Cursors turning off when the loop goes on in the lower zone; the
  selection range's Range Start, Range End and Range Length on the info line and typed there, a start past the end
  refused, and the nudge keys and a toolbar nudge button moving the range and its edges and lanes without undo steps;
  the Draw tool selecting a point and two with Shift, Delete removing the selected points in one undo step, Move Left
  and Right nudging them, and the bend handle bending the line between two points, with a level line having none.
- `tests/trackloop_tests.cpp`: the audio part editor's loop taking the active audio part's range, repeating its part's
  audio events up to the project's length while its editor is open, cutting them at the loop's edges and at their
  part's, keeping a long fade in, the crossfades of its repeats, repeating in ticks after a tempo change, hiding those
  after the loop and leaving other events alone, the project's end not growing, lane cleanup ignoring the loop,
  starting anew with the project's cycle, and stopping when the loop is turned off or the editor closes.
  `tests/bounce_tests.cpp` bounces an event whole while a loop is on.
