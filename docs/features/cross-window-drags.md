# Drags between windows

What is dragged from one GNUbase window can be dropped on another one: sample editor regions, pool clips and the
sampler panel's Drag MIDI Phrase to Project on the project window (reference manual pp. 626, 745-746, 720), an audio
event on the sampler panel in a window of its own (p. 710), arranger events on the arranger editor (p. 409), and
chord events on the chord pads or the Inspector in windows of their own (pp. 1336-1337).

## Where the window system knows window positions

On Windows, macOS and X11 the window pressed keeps the mouse while the button is held, and hears of it outside its own
area too. Its RmlUi drag ends with `dragend` wherever the button goes up, and `Shell::windowPoint` maps that point through
the windows' places on the desktop into the other window's pixels. `AppUi` hands it to what takes the drop there
(`EventDisplay::dropRegion`, `dropPoolClips` and `dropPhrase`, `SamplerPanel::dropEvent`, the arranger editor's
`arrangerdrop` and the chord pads' and the Inspector's `chorddrop`).

## Native Wayland

On Wayland no application knows where its windows are, so the point can't be mapped (#2128). There the window system's
own drag-and-drop carries the drag (#2801), as it tells the window under the mouse where the mouse is in it:

1. The mouse leaves the window with the button held (`WindowEvent::draggedOut`). `Shell::onDragOut` asks the app whether
   the drag may end in another window (`AppUi::dragsToOtherWindow`). A fader or a marquee doesn't, and goes on as before.
2. `WindowSystem::beginDrag` starts the window system's drag. From then on the window has no mouse. SDL lets the button
   go, which `SdlWindowSystem` keeps from the window's context, so the RmlUi drag goes on.
3. While the mouse is over the window the drag came from, `DragMoved` moves RmlUi's mouse there, so the drag looks and
   snaps as if it had never left.
4. `DragDropped` ends the RmlUi drag. On another window it ends outside its own, where the mouse left it, and
   `Shell::windowPoint` gives the place of the drop instead of a mapped one. So what takes the drops, with its snapping,
   lanes and time bases, is the same as on the other platforms. The modifier keys are those held at the drop.
5. A drag dropped on no GNUbase window, or cancelled by the compositor, ends with `DragEnded` alone: outside its window,
   with no place in another one. It creates nothing and moves nothing. Arranger events also stay where they are when they
   are dropped on a part of the arranger editor that doesn't take them, as the distance the mouse went is unknown.

The drag's payload has the private MIME type `application/x-gnubase-drag`, so other applications don't take it, and names
only the window the drag started in: what is dragged stays with its source. The shell takes no payload but that of the
drag it started. If the compositor has no drag-and-drop with an end (`wl_data_device_manager` before version 3), a drop
on another window creates nothing.

SDL can only be a drop target, so GNUbase's fork adds `SDL_StartTextDrag` and `SDL_EVENT_DRAG_FINISHED`
([dependencies.md](../dependencies.md)). A window dropped on gets SDL's usual `SDL_EVENT_DROP_TEXT`, with the MIME type as
its `source`.

KWin, KDE Plasma's compositor, tells which window is under a drag only with the mouse's next move after the drag began.
So if the mouse shoots out of its window and stops on the other one before Kuhbeat has asked for the drag, a drop without
another move creates nothing.

Not there: a picture of what is dragged next to the mouse, and drags to and from other applications.

## Checks

- `tests/shell_tests.cpp`: on a fake window system, a drag dropped on another window, back in its own or nowhere, its
  modifiers, another payload, a window that closes meanwhile, and no system drag where positions are known, the app
  doesn't want one or the window system has none.
- `tests/wayland_tests.cpp` (Linux): SDL's Wayland driver against a small compositor of the tests' own
  (`tests/wayland/compositor.h`), which needs no display: drags dropped on another window, in their own and on none, a
  window closed under the drag, the next drag afterwards, and a compositor that ignores the request because the button
  went up first.
- The same file starts the whole app under KWin on a virtual screen (`tests/wayland/kwin.h`), with a socket, settings and
  input of its own, and drags a pool clip with the mouse: dropped on the project window, back in its own, on the desktop
  and cancelled with Escape. It is skipped where `kwin_wayland` isn't installed, as on CI's runners.
- Tried the same way on KWin 6.6: each of the drags named at the top but the chord events, dropped on the other window, on the desktop and
  cancelled with Escape, and all but the audio event also back in their own window. Pool clips, phrases, audio events and
  arranger events at scales of 1, 1.5 and 2, regions only at 1 and 1.5. With and without window frames, with overlapping
  windows, across two monitors and with Shift held at the drop: only pool clips. Not tried on GNOME or a wlroots
  compositor (#2801).
- `UiApp::dragAcross` drags in the whole app as on native Wayland, on every platform's driver, by sending the drag's SDL
  events: `tests/sampleeditor_ui_tests.cpp` (regions), `tests/poolpanel_tests.cpp` (clips), `tests/sampler_ui_tests.cpp`
  (audio events and phrases) and `tests/arranger_ui_tests.cpp` (arranger events), and `tests/chordtrack_ui_tests.cpp` (chord events).
