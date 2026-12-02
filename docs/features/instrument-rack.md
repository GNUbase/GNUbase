# Instrument rack and instruments window

The instrument rack (#118, reference manual pp. 93–94, 985–987) lists the instruments loaded on instrument tracks. It
uses the engine's existing instrument tracks and MIDI routing; it does not add another kind of channel.

## Opening the rack

`window.instrumentRack` opens the Instruments tab in the project window's right zone. Studio > Instruments
(`window.instruments`) opens that panel in a separate window. Both show the same rack, and the window's Dock button
returns it to the right zone. The docking system keeps its layout and handles live reload as for other panels.

Each entry shows its track's name and the loaded instrument's name from `processor.list`, in project track order. Tracks
without a loaded instrument have no entry. The rack follows changes from every engine client, including renaming tracks,
changing their instruments, removing tracks, undo, redo and replacing the project.

## Adding tracks

Add Track Instrument opens the existing add-track dialog on its Instrument page, in the rack's window. Its choices,
Count, placement and undo behavior are those of [the add-track dialog](add-track.md).

Add MIDI Track on an entry adds a MIDI track with that instrument track's name and its channel as the output, through
one `track.add`. Undo removes that MIDI track in one step. The rack shows the engine's error if the track cannot be
added, for example if another client removed the instrument while the rack was still showing it.

## Remaining work

This first slice covers the track instruments already supported by the engine. Standalone rack instruments, third-party
instrument selection, instrument control panels, quick controls and the remaining per-instrument controls follow in
later slices. Existing instrument-track creation, parameter commands and plugin hosting are reused rather than changed
here.

## Checks

`tests/instrumentrack_ui_tests.cpp` drives the real app through UI automation: track and instrument names (including
markup characters), unloaded instruments and unrelated tracks, changes from another client, undo, redo and project
replacement; a MIDI track routed to the chosen one of two instruments with undo and redo; and the floating rack's
Instrument page, adding a track there, docking it and opening the same page in the right zone.
