# Media rack

The media rack (#196, reference manual pp. 95-97, 761-772) is the Media tab of the project window's right zone: it finds
media files, instruments, effects and track presets and brings them into the project. The code is `ui::MediaRack`
(`src/ui/mediarack.{h,cpp}`) and `src/app/appmedia.cpp`, which owns the panel, its commands and what its items do in the
project window. What it shows of files comes from the [media library](media-library.md).

- **Opening it.** Media > Media Rack (`window.mediaRack`) shows it in the right zone. Media > Media Browser
  (`window.mediaBrowser`, F5) shows the same rack in a window of its own, where the reference has its separate browser
  window (p. 772); the window's Dock button or `window.mediaRack` brings it back.
- **Pages.** The Home page has a tile for each of the others: Instruments and Effects (what the
  [plugin manager](plugin-manager.md)'s active collections offer), Loops & Samples (the library's files), Track Presets,
  Favorites and File Browser. Back goes to the page before, Home to the tiles, and the line beside them says where the
  rack is.
- **Search.** The search field looks through the page's names; on Loops & Samples and in the File Browser it is the
  library's text search, with its operators, and on the Home and Favorites pages it searches the whole library, as Show
  All Results shows it.
- **Results.** Files show their length and tempo. Media Types and the lists Category, Style and Key filter them; each
  list has the values that the files have, with how many have them, and Reset Filter clears them. At most 500 rows show,
  and the message line says of how many. The rack follows what other clients change in the library.
- **Favorites and folders.** Add Favorite takes a folder from the system's dialog, or in the File Browser the selected
  folder or else the one shown; a favorite is a tile that opens its files, and Remove Favorite is in its context menu.
  In the File Browser a double click opens a folder, Up the one around it, and Scan Folder turns the scan of the
  selected folder, or of the one shown, on or off; it is disabled for a folder inside a scanned one, which is scanned
  with it. Folders that are scanned have the state class `.scanned`. Rescan, on the Favorites page, scans all folders
  again.
- **Context menu.** It works on the selected rows; a right click on a row that isn't selected selects it alone.
- **Attributes.** Edit Attributes in the rows' context menu opens `resources/ui/media-attributes.rml` for the selected
  files that the library knows, with the values they share. OK sets those that the user changed.
- **Previewer** (pp. 783-785). Preview plays the selected audio file from its start with `audition.start` and its `file`
  parameter ([audition.md](audition.md)), without adding it to the project; Loop repeats it, Auto Play plays each file
  once it is selected, and the slider sets the level of the next preview. Space does as Preview in the list, while the
  user setting `transport.playbackToggleLocalPreview` is on. The three are the user setting `ui.mediaPreview`.
- **Into the project** (pp. 769-770, 801-802). A double click, Enter or Insert into Project puts files onto new tracks at
  the project cursor, adds a track with the instrument, an effect track with the effect, or the preset's tracks. Files
  dragged out are dropped as files from the system's file manager are ([file-import.md](file-import.md)), so tracks, the
  sampler panel and drum pads take them. Files the media library tags as drums or effects start with Global Transpose
  Independent (p. 421, [transpose.md](transpose.md)). An instrument dropped on the track list or the event display makes
  a track; an effect makes an effect track on the track list or below the tracks, and an insert on a track's lane; a
  track preset dropped on a track gives that track its sound, elsewhere it adds its tracks. An effect track with its
  effect is one undo step. Why the engine refused something shows in the dialog of failed imports.

## Not yet

In #196: the previewer's waveform with selection ranges, Wait for Project Play, Link to Project Tempo, transposing, half
and double speed (pp. 784-785); previews of MIDI files and presets (pp. 785-790); instrument, effect, FX chain and strip
presets and user presets as pages; dropping onto the inspector's and the mixer's insert slots and onto an instrument
track's inspector to exchange its instrument (pp. 769-770); pictures of plugins (pp. 771-772); sorting by collection
folder, category or vendor (p. 766); result columns, shuffling, showing a file in the system's file manager, moving and
deleting files (pp. 778-780); Forward (p. 765); naming a favorite when it is added, and Add Favorite in a folder's
context menu (p. 771); taking single subfolders out of a scan (p. 776); the browser window's own layout with the logical
filter, the rating filter and the attribute inspector (pp. 772-800).

## Checks

`tests/mediarack_ui_tests.cpp` drives the rack in the app's UI: the pages, search and filters, favorites, the attributes
dialog, the context menu's selection, the file browser, its search and its scans, previews by hand, with Space and on
selection, inserting and dropping files, instruments, effects and track presets with their undo steps, the window that
F5 opens and a drag from it into the project, and the pseudo-localization of the rack and its dialog.
