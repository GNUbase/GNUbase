# Mouse pointers by context

The mouse pointer shows what a drag or click does where it is (#1857). Style sheets choose it with RmlUi's `cursor`
property, by an element's class, state or attribute; code never sets a pointer. The pointers themselves, GNUbase's
own in `resources/cursors` and the OS's by their CSS names, are in [svg.md](svg.md); the event display's pointers per
tool in [tools.md](tools.md).

| Where | Pointer | Reference manual |
| --- | --- | --- |
| Splitters in a row (zones, track list) | `ew-resize`, the OS's left-right double arrow | |
| Splitters in a column (lower zone), the MIDI inserts' divider, the history's separator | `ns-resize` | |
| The lower edges of tracks and automation tracks in the track list, which a press drags | `ns-resize` | p. 217 |
| Text fields (`input.text`, `input.password`, `textarea`) | `text`, the I-beam | |
| The locators' handles in the project window's ruler | `ew-resize` | p. 314 |
| The locator range in the ruler, which a drag moves | `pointer`, a hand | p. 315 |
| Event lower corners, sampler zone edges and markers, sample editor regions and hitpoints | `resize` | pp. 347, 640 |
| The sample editor's snap point | `pointer`, a hand | p. 628 |
| A mixer channel's name, which a drag moves | `pointer` | p. 496 |
| The pitch segments in the sample editor, which a drag moves up and down | `pointer`, a hand | p. 674 |
| A pitch segment's tilt control, which a drag tilts up or down, and with Alt rotates | `ns-resize` | pp. 680-681 |
| A pitch segment's anchor and straighten range controls, which a drag moves left or right | `ew-resize` | pp. 680, 682 |
| A pitch segment's start or end, which a drag warps in time, and with Alt resizes | `ew-resize`, `resize` with Alt | pp. 671, 682 |
| A pitch segment's bottom edge in the sample editor, which a click splits | `tool-split` | p. 669 |
| A pitch segment's bottom corners in the sample editor, which a click glues to the segment before or after | `tool-glue` | p. 670 |
| Free Warp in the sample editor, the time warp tool in the event display | `tool-timewarp`, a clock with arrows | pp. 655, 1466 |
| The key editor keyboard's left part, which scrolls and zooms | `move`, the four-way arrow | p. 1261 |
| The key editor's note display, by the tool (`[tool]` on `.key-editor`) | `tool-draw`, `tool-line`, `tool-erase`, `tool-split` for trim and split, `tool-glue`, `tool-mute` | p. 1215 |
| The audio part editor's lanes, by the tool | `tool-erase`, `tool-split`, `tool-glue`, `tool-mute`, `tool-play` for play and scrub | pp. 693, 700-701 |
| The drum editor's note display with the drumstick | `tool-drumstick` | p. 1224 |
| A note's ends where a press resizes it: the object selection tool's without Shift or Ctrl (Cmd), the drumstick's with Show Note Length | `resize` | pp. 1213-1214, 1242 |
| A note that a drag with Alt copies, with the object selection tool of the key, drum or in-place editor | `copy` | p. 1141 |
| Pitchbend events in the controller display, with the object selection tool | `pointer` | p. 1176 |
| The controller display, by the tool of the key, drum or in-place editor: every lane but the Articulations lane with the draw and line tools, controller events with the erase tool, articulations with the erase and mute tools and the Articulations lane's rows with the draw tool | `tool-draw`, `tool-line`, `tool-erase`, `tool-mute` | pp. 1176, 1180-1181, 1186, 1288-1289 |
| The list editor's event display with the draw, trim and mute tools, its rows with the erase tool | `tool-draw`, `tool-split` for trim, `tool-erase`, `tool-mute` | pp. 1245, 1255 |
| The pattern editor's steps with the draw tool, or with Alt and the step selection tool | `tool-draw` | p. 924 |
| Edit Hitpoints with Alt away from a hitpoint, and on a hitpoint's line with Shift | `tool-draw`, `crosshair` | p. 640 |
| A warp marker with a modifier key in Free Warp | `tool-erase` | pp. 654, 656 |
| A dock tab or a setup pane's section button while it is dragged, where its drop does nothing: anywhere but over another tab of its own tab group or another section button of its own pane | `not-allowed` | |
| A chord pad dragged over another one: with Alt, which copies its chord there; over a locked pad, which takes neither a swap nor a copy, and a locked pad dragged without Alt, which can't be swapped away | `copy`, an arrow with a plus; `not-allowed` | pp. 1361-1362 |
| An event that the object selection tool's press drags, with the copy tool modifier (Alt) held, which copies the drag; where Alt is also Split Event's, the copy pointer wins over the split one, as a press drags | `copy` | pp. 268, 270 |
| A selection range's contents, which a press inside the range on one of its tracks drags, with Alt held | `copy` | p. 291 |
| An event in the list editor's event display, which a drag with Alt copies; not at a note's end, where a drag resizes it | `copy` | p. 1255 |
| A step of the inspector's Current Arranger Chain list, which a drag with Alt copies; not on a step's buttons, where a press runs a command | `copy` | p. 410 |
| The locator range in the key and drum editors' ruler, which a click switches cycle mode on; the locators' handles and the part borders, which a drag moves | `pointer`; `ew-resize` | pp. 315, 1143 |
| Things a click opens something from, as a link does: the status line's Record Format, which opens Project Setup, and the list editor's Attributes cells of notes and articulations with the object selection tool, which open the articulations' menu | `pointer` | p. 1291 |
| The value widgets (knob, fader, slider, value field), dialog title bars and dock tabs | the OS's arrow: a drag there does what the element plainly is for, turning the knob or moving the dialog or the tab, so they get no pointer of their own | |

Where the pointer depends on where the mouse is or on the modifier keys, code names what a press there does in the
element's `pointer` attribute (`ui::setPointer`), and the style sheets choose the pointer by it: the event lanes'
`.event-area`, the key editor's `.key-editor-grid`, the pattern editor, the sample editor, the list editor's
`.list-event` and the inspector's Arranger Chain list's rows. Their editors take the modifier keys from mouse moves,
and from the keys going down and up anywhere in the window while the mouse rests: their document hears the keys, and
the pointer is for the element under the mouse (`ui::heldModifiers` counts the key itself before the event's modifiers
say so).

The in-place editors lie in the event lanes, but the project window's tool doesn't choose their pointers: while the
mouse is over one, the event lanes' `.event-area` has no `pointer`, so where the in-place editor's own tool sets none,
over its note display with the object selection tool or a controller lane's empty area with the erase tool, the OS's
arrow shows (#2171).

While RmlUi drags an element with `drag: drag-drop`, the pointer is the dragged element's, not that of the element
under the mouse: the docking code names `no-drop` in the dragged tab's or section button's `pointer` attribute on
each move where a drop would do nothing, and removes it when the drag ends. The chord pads aren't such a drag; their
panel names `copy` or `no-drop` in `.chord-pads`'s `pointer` attribute from the mouse moves while a pad is held, and
from the Alt key going down or up anywhere in the window while the mouse rests, which the document hears.

An element that RmlUi drags (`drag: drag`, as splitters, the sampler's markers and the value widgets have) keeps its
pointer while the drag goes on, also when the mouse leaves it, until the button goes up.

**Tests.** `tests/pointers_ui_tests.cpp` hovers splitters, the MIDI inserts' divider, the history's separator, a text
field, the ruler's locator range and handles, a mixer channel's name, the event lanes with the time warp tool and the
key editor's note display with each tool and at a note's ends, also with the modifier keys going down and up while the
mouse rests, through the automation API and reads the pointer as MCP's `ui_windows` reports it, and checks that a
splitter's drag keeps its pointer outside it until release; `tests/sampleeditor_ui_tests.cpp` does so for the snap point
and Free Warp, `tests/pitchsegments_ui_tests.cpp` for the pitch segments, their split and glue controls and their ends,
`tests/hitpoints_ui_tests.cpp` for Edit Hitpoints' modifiers, also while the mouse rests,
`tests/audioparteditor_ui_tests.cpp` for the audio part editor's tools, `tests/drumeditor_ui_tests.cpp` for the
drumstick, `tests/controllerlanes_ui_tests.cpp` for pitchbend events and the tools on the lanes
(`tests/pointers_ui_tests.cpp` in the drum and in-place editors, also with the project window's draw tool chosen),
`tests/listeditor_ui_tests.cpp` and `tests/patterneditor_ui_tests.cpp` for those editors' tools and the pattern editor's
Alt, the list editor's also for its Attributes cells. `tests/pointers_ui_tests.cpp` also drags a dock tab and a setup
pane's section button over places that take them and places that don't, a chord pad with and without Alt and over a
locked pad, also with Alt going down and up while the mouse rests during the drag, hovers an event in the event display
and a range's contents with Alt, the list editor's events with Alt and the arranger chain's steps with Alt, each also
with Alt going down and up while the mouse rests, and hovers the status line's Record Format. `tests/svg_tests.cpp`
checks that every `cursor` name in the style sheets and documents is one of the OS's pointers or one of GNUbase's with a
picture and a hotspot.
