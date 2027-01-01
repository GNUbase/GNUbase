# Canvas elements

What editors show on a timeline is drawn by seven custom RmlUi elements (#55): `<event-lanes>`, `<event-names>` and
`<part-contents>` (#1313), `<waveform>`, `<curve>`, `<fade-lines>` (#138) and `<ruler>`. They build geometry from data
that code gives them and draw it through RmlUi's render interface, so they work wherever the UI does (SDL_GPU on Metal,
Direct3D 12 and Vulkan, [render-backend.md](../render-backend.md)). The code is in `src/ui/canvas.h`. The event display
(#84), the waveform cache (#83), the key editor and the automation lanes fill them.

## Elements

| Element | Data (C++) | Draws |
|---|---|---|
| `<event-lanes>` | `setLanes`: lanes with a height in dp and their events (start, length and an optional color), by start | events as rectangles in `color`, or in their own color, which is user data such as an event's or its track's color ([colors.md](colors.md)), outlined in `stroke-color` or, for an own color, `own-color-tint`, `event-inset` off their lane's edges: the events of tracks, or a key editor's notes with one lane per pitch |
| `<event-names>` | `setLanes`: lanes with a height in dp and the names of their events (start, length, text), by start | each name in `color` and the element's font at its event's top left, `event-inset` off the lane's top (in lanes high enough for a line then) and a quarter em in from the event's left edge; a name too long for its event cut to the characters that fit, or left out with the attribute `hide-truncated`, and one of which no character fits left out |
| `<part-contents>` | `setLanes`: lanes with a height in dp and their MIDI parts (start, length, notes with start, length, pitch and ticks, controllers with a position and a value from 0 to 1, whether it shows drum symbols or scores, its key signature and time signature), by start | inside each part's box, `event-inset` off the lane's edges, the notes as lines in `color` from the part's highest pitch at the top to its lowest at the bottom, each a pitch's share of the box high, at most a sixth of it, a single pitch in the middle, with drums as diamonds a line high, at least 4 dp but at most the box's height and the part's width, centred on their starts inside the part's box on whole pixels, or with scores as notation in `color` on a five-line staff in `stroke-color`, with the clef chosen from the part's range and ledger lines past the staff: hollow noteheads for half and whole notes, stems, flags or beams grouped by the part's time signature, key-aware spellings from its key signature, and sharps, flats and double accidentals before the noteheads, or with a drum map's `percussion` as percussion notation by its score settings ([event-display.md](event-display.md)); the controllers as bars `stroke-width` wide in `stroke-color` up from the bottom, their value of a quarter of the box high, at least a pixel. Nothing shows past its part |
| `<waveform>` | `setPeaks`: a time span and peak columns per channel as `media.peaks` returns them; `setVolume`: the event's volume and curve, which scale each pixel's peaks | the channels one above the other in `color`, or in an own color with `own-color-tint` over it, `event-inset` off its lane's edges inside its padding; a pixel shows the lowest and highest sample of the columns it covers, silence a line one pixel high |
| `<curve>` | `setPoints`: points with a value from 0 to 1 and the shape of the segment that starts at them, by position | a line in `stroke-color`, `stroke-width` wide, level with the first point before it and with the last after it; steps, ramps and bent curves as the engine plays them (`engine::automationBend`) |
| `<fade-lines>` | `setLanes`: per lane its height in dp, the fades of its audio events (start, length, shape, in or out), their volume lines (start, end, volume, curve points in clip frames) and the positions of fade handles and event volume controls | each fade's curve as the engine plays it (`engine::fadeGain`) inside `event-inset` off the lane's edges, and each volume line as the engine plays it (`engine::curveGain`) up to +6 dB at the top, in `stroke-color`, `stroke-width` wide; the handles as squares `handle-size` wide (6 dp by default) at the top of the inset lane, the volume controls as such squares at its bottom, and squares at the selected events' curve points, in `color`, the selected points in `stroke-color`, and a square half as wide half way between two points for a curve's bend handle ([fades.md](fades.md), [volume-curves.md](volume-curves.md)) |
| `<ruler>` | `setScale`: how to divide the timeline and label it (`RulerScale`: the marks between two positions, labelled ones at least a given distance apart) | ticks in `stroke-color` along the bottom, labelled ticks to the top, labels in `color` and the element's font, at least their width and an em apart. The default counts in decimal steps of 1, 2 and 5; `ui/timeformat.h` has bars and beats, seconds, timecode and samples ([event-display.md](event-display.md)) |

- **Time axis.** Positions are in whatever units the code that fills an element uses: ticks, samples or seconds. The
  attributes `start` (the position at the left edge, default 0) and `scale` (units per dp, default 1) map them to the
  screen, or `start` and `end` (the position at the right edge, past `start`), which fit that stretch into the element's
  width whatever it is, as the list editor's ruler over its event display (#719); `scroll-top` (dp, default 0) scrolls
  `<event-lanes>` down. Attributes make the view visible to the MCP UI tools' DOM and settable from Lua; elements that
  show the same timeline get the same `start` and `scale`.
- **Looks.** Colors, line widths and sizes come from the style sheets, as for every widget ([themes.md](themes.md)):
  `color`, and the properties `stroke-color`, `stroke-width` and `handle-size` (a length, 6 dp by default: the size of
  the fade and volume handles of `<fade-lines>`), which `ui::RmlUi` registers when it starts, along with the elements,
  so every document has them. Each theme styles the four elements; a change of style or theme builds them again. Code
  only gives them data.
- **Colors that are user data** (an event's or its track's color, `TimeSpan::color`, #94) show as the style sheet says
  (#1312): `own-fill-opacity` (a number from 0 to 1, default 1) is how opaque an event's body is in its own color;
  `own-color-tint` (`none` by default, or a color) is laid over the own color by its alpha, for the event's outline
  and for a `<waveform>` with an own color, which otherwise use `stroke-color` and `color`; `event-inset` (a length,
  default 0) keeps `<event-lanes>` events that far off their lane's top and bottom, in lanes higher than twice the
  inset. The defaults draw as before, so only style sheets that ask change. The themes tint the event
  display's events this way (#1312). `event-radius` (a length, default 0) rounds the corners of `<event-lanes>` events,
  bodies and outlines, inside the same box, and of the plates that `<event-names>` puts behind the names when it has a
  `stroke-color`, so that a name reads over its event's waveform (#3365).
  - **The tint outlines on its own** (#1332): an event with an own color is outlined in the tinted color whenever
    `own-color-tint` isn't `none`, `stroke-width` wide, even if `stroke-color` is transparent and events without a
    color have no outline. A tint asks for the own color's outline; a style sheet that wants none sets the tint to
    `none`. Events that reach past the build's edges end that width and a pixel outside it, so their outline there
    stays out of view.
  - **Waveforms take the inset themselves** (#1332): a `<waveform>` is as high as its lane, so it keeps `event-inset`
    off the lane's edges inside its padding, which the shared style sheet gives it (`2dp 0`), as `<event-lanes>` keeps
    events, unless that would leave the waveform no pixel, as in lanes no higher than twice the inset, where events
    drop it. The themes set the same inset on events and waveforms, so the waveform stays inside the event's outline
    without padding of its own.
  - The element reads these properties once per build, not per event.
  - **Lines, markers and part marks keep the inset too** (#1332): `<fade-lines>` keeps `event-inset` off the lane's
    edges for its fade and volume lines, fade handles and volume controls, as the events do. The themes give
    `fade-lines` and `.marker-events` the same inset, so marker events stay inside their lanes' events too. Part marks
    sit inside the event's inset upper corner.
- **Brightness and opacity** (#1313): the attribute `brightness` (0 to 1, default 0.5) of `<waveform>` and
  `<part-contents>` draws the waveform or the notes as the style sheet's color at 0.5, dimmer toward transparent
  below and lighter toward white above (`ui::brightened`), as `controller-brightness` of `<part-contents>` draws its
  controllers; `body-opacity` (0 to 1, default 1) of `<event-lanes>` makes the events' bodies, not their outlines,
  more transparent. The event display sets them from its preferences
  ([event-display.md](event-display.md)); a change builds the element again. A transparent body isn't drawn at all.
- **Pixels.** Positions snap to whole pixels and line widths round to whole pixels, so edges stay sharp at every dp
  ratio. What an element draws is clipped to its content box by scissor, which is screen-aligned: canvas elements
  can't sit inside a transform.

The `<waveform>` attribute `gain` (default 1) magnifies the displayed amplitude, clipped to each channel's full scale,
without changing the audio. Changing it rebuilds the geometry. The sample editor's vertical zoom and level scale use it;
`tests/sampleeditor_ui_tests.cpp` checks the waveform's pixels before, during and after a vertical zoom.

## Virtualized drawing

Thousands of events can't each be an element: RmlUi lays out, styles and draws every element in a document, in view
or not. A canvas element is one element that builds its geometry, and only for what is around the view:

- A build covers the view and one view's width and height on each side: three by three views. Scrolling within that
  only moves the geometry (one translation per frame, no new vertices), so scrolling builds once per view's width or
  height scrolled. A change of data, scale, size, dp ratio or style builds again.
- `<event-lanes>` finds the lanes in range by binary search over their tops, and in each lane the first event in range
  by binary search over the starts, from the frame's start minus the lane's longest event, so a build costs the events
  it draws, not the events there are. `<curve>` does the same over its points, `<waveform>` loops over the pixels in
  range, and `<ruler>` over its ticks.
- Vertices are relative to the build's corner, so they stay small at any position on a long timeline; positions are
  doubles until then.
- An event costs 12 vertices with an outline (a ring and a fill), 4 without; an event narrower than twice the outline is
  drawn in the outline's colour.

## Benchmark

`gnubase-canvas-bench` (`tests/bench/canvas_bench.cpp`, built with the tests, run by hand as it needs a display and a
GPU) draws 10,000 events on 100 tracks, every other one in a color of its own (#1332), under a ruler in a 1600 by 1000
window, with vsync and the default theme's event look, as the app does. It runs three phases and prints the frames per
second against the display's refresh rate and the frames that came later than one and a half refreshes; it fails if a
phase falls behind the refresh rate:

1. scrolling a view of a tenth of the project and 16 of the tracks, 4 dp a frame across and 2 dp down and up;
2. scrolling with all 10,000 events in view;
3. zooming with all 10,000 events in view, which builds every event every frame.

On a 180 Hz display (Release build, Direct3D 12, a desktop GPU of 2023 and a 16-core desktop CPU, 2026-10-30), every
phase keeps up with the display, including zooming, which builds all 10,000 events every frame. These numbers were
measured before the benchmark drew half of its events in colors of their own (#1332), so they don't cover the
colored events' extra fills and outlines; run it again to get current ones:

| Phase | Frames per second | Frames later than 1.5 refreshes | Builds |
|---|---|---|---|
| Scrolling, zoomed in | 179.6 | 1 of 539 | 2 |
| Scrolling, all events in view | 180.1 | 0 of 541 | 1 |
| Zooming, all events in view | 179.0 | 1 of 538 | 538 |

Run it after changing the canvas elements or the render backend:

```bash
build/windows-x64/bin/Release/gnubase-canvas-bench
```

## Checks

- `tests/canvas_tests.cpp` (fake window system): the elements and their style properties are registered; events are
  filled and outlined in the style sheet's colors, which change with the style; of 10,000 events only those around the
  view are built, scrolling within the build only moves it, and zooming, resizing and new data build again; a waveform
  pixel shows the peaks of the columns it covers; own colors at `own-fill-opacity` and with `own-color-tint`, which
  outlines colored events also without a `stroke-color` and keeps them out of view past the build's edges, a scores
  part's noteheads, stems, staff, clef and ledger lines, hollow heads, flags and beams grouped by the time signature,
  key spells with sharps, flats and double accidentals, and the treble and bass clefs chosen from its range, a drum
  map's notation with its display notes, noteheads, voices and technique marks on a percussion staff, and `event-inset`
  on events, waveforms and fade lines with their handles and volume controls, also in lanes too low for it; a curve
  builds only the segments around the view; the ruler's decimal scale and its marks; an `end` fitting its stretch into
  the element's width, also once it narrows; the default theme's Highlight Borders outline of selected events (#1332,
  #1830).
- `tests/window_tests.cpp` draws all four through SDL_GPU at dp ratios 1 and 2 and checks their pixels: positions,
  outlines, clipping at the box, the waveform's full scale and silence, the curve's ramp, step and level, the ruler's
  ticks and labels, and scrolling.
- `tests/canvas_tests.cpp` also checks that `event-radius` keeps an event's extent and leaves its box's corners empty,
  and that a name's plate is as wide as the name with its margin and none without a `stroke-color` (#3365).
- `tests/theme_tests.cpp`: every theme sets `own-fill-opacity`, `own-color-tint` and `event-inset` to something other
  than their defaults, and none pads waveforms; every theme insets fade lines and marker events and dims muted events'
  notes and names (#1830, #1332).
- `tests/uiapp_tests.cpp` compares the project window with golden images: `event-display.png` with an uncolored part,
  `event-colors.png` with a colored audio event and its waveform, colored parts plain, selected and muted, a part in
  the theme's look, parts' notes as notation in `event-scores.png`, and a drum part's in `event-drum-scores.png`.
