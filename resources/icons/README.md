# GNUbase UI icons

Style: 24 × 24 viewBox, 2 px rounded outline strokes, 2 px padding, simple geometry, and solid shapes only when they improve small-size legibility. All artwork is monochrome and inherits `currentColor`.

Documents show an icon with `<svg src="…/icons/transport-play.svg"/>`. It is rasterized at its size on screen, and `currentColor` takes the element's `image-color`, which themes set in their style sheets ([docs/features/svg.md](../../docs/features/svg.md)).

- `transport-play.svg` — Start playback.
- `transport-pause.svg` — Pause playback.
- `transport-stop.svg` — Stop playback.
- `transport-record.svg` — Start recording.
- `transport-loop.svg` — Toggle loop playback.
- `transport-to-start.svg` — Move playhead to the start.
- `transport-to-end.svg` — Move playhead to the end.
- `transport-rewind.svg` — Rewind.
- `transport-forward.svg` — Fast forward.
- `transport-punch-in.svg` — Punch into recording at the left boundary.
- `transport-punch-out.svg` — Punch out of recording at the right boundary.
- `transport-metronome.svg` — Toggle the metronome.
- `transport-tempo-track.svg` — Activate the tempo track (a tempo curve).
- `transport-tap-tempo.svg` — Tap the tempo.
- `transport-constrain-latency.svg` — Constrain delay compensation (a clock held between two bars).
- `tool-pointer.svg` — Select and move objects.
- `tool-range.svg` — Select a time range.
- `tool-combine-selection.svg` — Combine the object and range selection tools.
- `tool-split.svg` — Split events with scissors.
- `tool-glue.svg` — Join adjacent events.
- `tool-erase.svg` — Erase events.
- `tool-zoom.svg` — Zoom the arrangement view.
- `tool-mute.svg` — Mute the selected event.
- `tool-draw.svg` — Draw events with a pencil.
- `tool-line.svg` — Draw lines and automation curves.
- `tool-trim.svg` — Trim events with a knife.
- `tool-audition.svg` — Audition the item under the pointer.
- `tool-color.svg` — Colorize events with a paint bucket.
- `track-mute.svg` — Mute the track.
- `track-solo.svg` — Solo the track.
- `track-record-arm.svg` — Arm the track for recording.
- `track-monitor.svg` — Monitor the track input.
- `track-read-automation.svg` — Read track automation (`R`).
- `track-write-automation.svg` — Write track automation (`W`).
- `track-trim-automation.svg` — Trim a track's automation (`T`).
- `track-lanes.svg` — Show stacked take lanes.
- `track-visibility.svg` — Show and hide tracks by a rule (an eye): Set Track Visibility Agents.
- `track-audio.svg` — Audio track.
- `track-instrument.svg` — Instrument track.
- `track-midi.svg` — MIDI track (5-pin DIN connector).
- `track-folder.svg` — Folder track.
- `track-group.svg` — Group tracks into one bus.
- `track-effect.svg` — Effect track (`fx`).
- `track-marker.svg` — Marker track.
- `part-stretched.svg` — An audio event or part that plays time-stretched (a waveform), in its upper right corner.
- `part-extension.svg` — An audio event whose clip has an extension (a plug), in its upper right corner.
- `part-grouped.svg` — An event or part grouped with others (two events in brackets), in its upper right corner.
- `part-independent.svg` — A part excluded from global transpose (an anchor), in its upper right corner.
- `lane-collapse-groups.svg` — Collapse all groups of the Articulations lane.
- `lane-expand-groups.svg` — Expand all groups of the Articulations lane.
- `lane-sound-slots.svg` — Show or hide the Articulations lane's sound slots lane.
- `layout-channel-zone.svg` — Show or hide the Channel zone.
- `layout-left-zone.svg` — Show or hide the left zone.
- `layout-lower-zone.svg` — Show or hide the lower zone.
- `layout-right-zone.svg` — Show or hide the right zone.
- `layout-mixer.svg` — Open the mixer layout.
- `layout-automation.svg` — Open the automation panel (an automation curve with its points).
- `automation-follows-events.svg` — Automation Follows Events: automation moves with its events (an automation curve above an event, and an arrow).
- `layout-editor.svg` — Open the piano roll editor.
- `layout-detach.svg` — Detach the panel into its own window.
- `general-add.svg` — Add a new item.
- `general-remove.svg` — Remove the selected item.
- `general-close.svg` — Close the current item or window.
- `general-settings.svg` — Open settings.
- `general-search.svg` — Search.
- `general-filter.svg` — Filter what a list or the track list shows (a funnel).
- `general-shuffle.svg` — Shuffle the results into a random order.
- `general-menu.svg` — Open the menu.
- `general-more.svg` — Show more actions, and the project template category More.
- `template-recording.svg` — The project template category Recording (a microphone).
- `template-production.svg` — The project template category Production (faders).
- `template-scoring.svg` — The project template category Scoring (notes).
- `template-mastering.svg` — The project template category Mastering (level bars under a ceiling).
- `general-arrow-down.svg` — Open a pop-up menu of settings, or a direction's event pop-up menu.
- `general-undo.svg` — Undo the last action.
- `general-warning.svg` — Something needs attention, such as an articulation that the track's map doesn't have.
- `articulation-staccato.svg` — The articulation symbol Staccato, as one of the symbols an articulation shows in place of
  its name; `articulation-staccatissimo.svg`, `articulation-accent.svg`, `articulation-marcato.svg`,
  `articulation-tenuto.svg`, `articulation-fermata.svg`, `articulation-trill.svg`, `articulation-mordent.svg`,
  `articulation-turn.svg`, `articulation-glissando.svg`, `articulation-down-bow.svg`, `articulation-up-bow.svg`,
  `articulation-harmonic.svg` and `articulation-stopped.svg` are the others (`midi::articulationSymbols()`,
  docs/features/articulation-maps.md).
- `general-redo.svg` — Redo the last undone action.
- `general-save.svg` — Save the project.
- `general-open.svg` — Open a project or file.
- `general-snap.svg` — Toggle snapping to the grid.
- `general-quantize.svg` — Apply quantize: move notes and events onto the grid.
- `general-zero-crossing.svg` — Toggle snapping to zero crossings.
- `general-color.svg` — Choose a color for the selected tracks or events.
- `general-lock.svg` — Lock the selected item.
- `general-link.svg` — Link selected items.
- `general-rhombus.svg` — A controller that has events, in the controller lane menus.
- `nudge-start-left.svg` — Nudge the start of the selected events or the selection range left.
- `nudge-start-right.svg` — Nudge the start right.
- `nudge-move-left.svg` — Move the selected events or the selection range left.
- `nudge-move-right.svg` — Move them right.
- `nudge-end-left.svg` — Nudge the end of the selected events or the selection range left.
- `nudge-end-right.svg` — Nudge the end right.
