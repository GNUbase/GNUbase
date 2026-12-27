# Media rack

The media rack (#196, reference manual pp. 95-97, 761-772) is the Media tab of the project window's right zone: it finds
media files, instruments, effects and track presets and brings them into the project. The code is `ui::MediaRack`
(`src/ui/mediarack.{h,cpp}`) and `src/app/appmedia.cpp`, which owns the panel, its commands and what its items do in the
project window. What it shows of files comes from the [media library](media-library.md).

- **Opening it.** Media > Media Rack (`window.mediaRack`) shows it in the right zone. Media > Media Browser
  (`window.mediaBrowser`, F5) shows the same rack in a window of its own, where the reference has its separate browser
  window (p. 772); the window's Dock button or `window.mediaRack` brings it back.
- **Pages** (p. 762). The Home page has a tile for each of the others: Instruments and Effects (what the [plugin
  manager](plugin-manager.md)'s active collections offer), Loops & Samples (the library's files), Presets, User Presets,
  Favorites and File Browser. Back goes to the page before, Home to the tiles, and the line beside them says where the
  rack is. The Presets page has a tile for each kind of preset: Track Presets, Plug-in Presets, Strip Presets, FX Chain
  Presets and Patterns (pp. 802-804), each showing the library's files of that media type; the User Presets page shows
  the user's own track presets (`track.presets`) and FX chain presets (`channel.fxChainPresets`), and double-clicking an
  FX chain preset loads it onto the selected track (`channel.loadFxChainPreset`, p. 803).
- **Search.** The search field looks through the page's names; on Loops & Samples and in the File Browser it is the
  library's text search, with its operators, and on the Home and Favorites pages it searches the whole library, as Show
  All Results shows it.
- **Results.** Files show their length and tempo. Media Types (p. 781: Audio Files, MIDI Files, MIDI Loops, Patterns,
  Track Presets, Plug-in Presets, Strip Presets, FX Chain Presets, Video Files, Projects) and the lists Category, Style
  and Key filter them; each list has the values that the files have, with how many have them, and Reset Filter clears
  them. At most 500 rows show, and the message line says of how many. The rack follows what other clients change in the
  library.
- **Favorites and folders.** Add Favorite takes a folder from the system's dialog, or in the File Browser the selected
  folder or else the one shown; a favorite is a tile that opens its files, and Remove Favorite is in its context menu.
  In the File Browser a double click opens a folder, Up the one around it, and Scan Folder turns the scan of the
  selected folder, or of the one shown, on or off; it is disabled for a folder inside a scanned one, which is scanned
  with it. Folders that are scanned have the state class `.scanned`. Rescan, on the Favorites page, scans all folders
  again.
- **Context menu.** It works on the selected rows; a right click on a row that isn't selected selects it alone.
- **Attributes.** Edit Attributes in the rows' context menu opens `resources/ui/media-attributes.rml` for the selected
  files that the library knows, with the values they share. OK sets those that the user changed.
- **Previewer** (pp. 783-785). Preview plays the selected audio file with `audition.start` and its `file` parameter
  ([audition.md](audition.md)), without adding it to the project, and the waveform above the controls shows the file
  (`audioFile.peaks`), with the selection range a drag on it makes: Preview then plays only that range, as `position`
  and `end`. Loop repeats the preview, Auto Play plays each file once it is selected, and the Preview Level slider sets
  the level of the next preview and, while one plays, changes what plays through `audition.setLevel` without restarting
  it. Wait for Project Play starts the preview when the transport plays and stops it when the transport stops. Link to
  Project Tempo plays the file stretched from its own tempo (the `tempo` attribute the library has for it) to the
  project's (`linkTempo` and `fileTempo`), and selection ranges don't apply then. Transpose by Semitones shifts the
  pitch (`transpose`), and Half Speed and Double Speed play it tape-style at half or double the speed (`speed`). A loop
  of slices (.rx2, .rex, .rcy) plays its slices at the loop's own tempo, where the import places them; the tempo options
  don't apply to it. Space does as Preview in the list, while the user setting `transport.playbackToggleLocalPreview` is
  on. All of them are the user setting `ui.mediaPreview`.
- **Into the project** (pp. 769-770, 801-802). A double click, Enter or Insert into Project puts files onto new tracks
  at the project cursor, adds a track with the instrument, an effect track with the effect, or the preset's tracks.
  Files dragged out are dropped as files from the system's file manager are ([file-import.md](file-import.md)), so
  tracks, the sampler panel and drum pads take them. Files the media library tags as drums or effects start with Global
  Transpose Independent (p. 421, [transpose.md](transpose.md)). An instrument dropped on the track list or the event
  display makes a track; an effect makes an effect track on the track list or below the tracks, and an insert on a
  track's lane; a track preset dropped on a track gives that track its sound, elsewhere it adds its tracks. An effect
  track with its effect is one undo step. Why the engine refused something shows in the dialog of failed imports.

## Not yet

In #196: previews of MIDI files, MIDI loops, presets and patterns (pp. 785-790), which need an instrument to play them
through; dropping onto the inspector's and the mixer's insert slots and onto an instrument track's inspector to
exchange its instrument (pp. 769-770); pictures of plugins (pp. 771-772); sorting by collection folder, category or
vendor (p. 766); result columns, shuffling, showing a file in the system's file manager, moving and deleting files
(pp. 778-780); Forward (p. 765); naming a favorite when it is added, and Add Favorite in a folder's context menu
(p. 771); taking single subfolders out of a scan (p. 776); the browser window's own layout with the logical filter, the
rating filter and the attribute inspector (pp. 772-800).

## Checks

`tests/mediarack_ui_tests.cpp` drives the rack in the app's UI: the pages, search and filters, favorites, the attributes
dialog, the context menu's selection, the file browser, its search and its scans, previews by hand, with Space and on
selection, the previewer's waveform, selection range and its speed, transpose, tempo-link, level and wait-for-play
options, the Presets and User Presets pages with their files and the FX chain preset loaded from one, inserting and
dropping files, instruments, effects and track presets with their undo steps, the window that F5 opens and a drag from
it into the project, and the pseudo-localization of the rack and its dialog. `tests/rexfile_tests.cpp` checks that a
loop of slices previews as its slices at its own tempo, and the previewer's speed, transpose, tempo link and live level
on other files; `tests/peaks_tests.cpp` checks `audioFile.peaks`.
