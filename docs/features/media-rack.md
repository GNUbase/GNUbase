# Media rack

The media rack (#196, reference manual pp. 95-97, 761-772) is the Media tab of the project window's right zone: it finds
media files, instruments, effects and track presets and brings them into the project. The code is `ui::MediaRack`
(`src/ui/mediarack.{h,cpp}`) and `src/app/appmedia.cpp`, which owns the panel, its commands and what its items do in the
project window. What it shows of files comes from the [media library](media-library.md).

- **Opening it.** Media > Media Rack (`window.mediaRack`) shows it in the right zone. Media > Media Browser
  (`window.mediaBrowser`, F5) shows the same rack in a window of its own, where the reference has its separate browser
  window (p. 772); the window's Dock button or `window.mediaRack` brings it back.
- **Pages** (p. 762). The Home page has a tile for each of the others: Instruments and Effects (what the [plugin
  manager](plugin-manager.md)'s active collections offer), Loops & Samples (the library's audio files, MIDI files and
  MIDI loops), Presets, User Presets, Favorites and File Browser. Home goes to the tiles, and the line beside the
  navigation buttons says where the rack is. Back and Forward walk the places that the rack was at, which a page, a
  folder that a double click opens, Up and a favorite add to, and which going forward to does not: going somewhere from
  a place that Back reached drops what Forward would have shown, since the way on from there is the new place (pp. 765,
  773). The Presets page has a tile for each kind of preset: Track Presets, Plug-in Presets, Strip Presets, FX Chain
  Presets and Patterns (pp. 802-804), each showing the library's files of that media type; the User Presets page shows
  the user's own track presets (`track.presets`) and FX chain presets (`channel.fxChainPresets`), and double-clicking an
  FX chain preset loads it onto the selected track (`channel.loadFxChainPreset`, p. 803).
- **Search.** The search field looks through the page's names; on Loops & Samples and in the File Browser it is the
  library's text search, with its operators, and on the Home and Favorites pages it searches the Loops & Samples
  files, as Show All Results shows them.
- **Results.** Media Types (p. 781: Audio Files, MIDI Files, MIDI Loops, Patterns, Track Presets, Plug-in Presets, Strip
  Presets, FX Chain Presets, Video Files, Projects) and the lists Category, Style and Key filter them; each list has the
  values that the files have, with how many have them, and Reset Filter clears them. At most 500 rows show, and the
  message line says of how many. The rack follows what other clients change in the library.
- **Result columns** (p. 778). Set up Result Columns above the results turns the attributes that `mediaLibrary.get`
  lists into columns: the names of the attributes are the menu's items, each switched on or off. The button and the
  columns' titles show on Loops & Samples and in the File Browser only, the pages that list the library's files. The
  Name column always shows, Select None leaves it alone, Use Defaults takes the media type's set away, which leaves
  every attribute its default of the length and the tempo, and All Available shows every attribute that the files on
  show have a value of. The columns are those of the media type that the results show, so Audio Files can have others
  than MIDI Files, or than all the types together, which is the set that applies while no type is chosen; what a set
  leaves out has its default. The user setting `ui.mediaColumns` keeps them, by media type and `all`. A value shows as
  the file has it, with its unit for the length ("2 s"), the tempo ("120 BPM") and the sample rate ("48000 Hz"), its
  decimals for a number that has no unit, Yes and No for a yes-and-no attribute, and the media type's own name for the
  Type column. Each column is as wide as its values need, so that the length and the tempo fit beside a long file name
  in the right zone's width; more columns than fit are reached by scrolling the rows sideways, and their titles above
  them go with them. A class of the style sheet names the library's own attributes (`.col-length`, `.col-tempo`), while
  a user's attribute, whose name is any text but a line break, keeps its name in the `column` attribute of its titles
  and cells, encoded, which no class of the Name column can come of.
- **Editing values in the results** (p. 807). Allow Editing in Results List, off until the user turns it on, lets the
  user type the value of a column of a file that the library knows: a double click on the value turns its cell into a
  field, with its text selected. The field takes every keystroke as part of the value, which only Enter, or leaving the
  field for another one, sends through `mediaLibrary.setAttributes`; Escape takes the value back, while a double click
  in the field only selects a word there and ends nothing. The value goes to the file, by its path, and not to the row
  it was typed in: a scan that ends, or another client's change, may bring files that move the rows, and the field then
  goes with the file, keeping what was typed, so that nothing is sent meanwhile. The values are those that the
  attributes dialog writes, the library's own that it offers and the user's own, and an empty field takes one away; a
  yes-and-no attribute reads and takes Yes and No, in any case too, and true and false, and a number attribute a
  number, with the precision it was typed with and nothing after it, and the rating one to five stars. A value that
  isn't one of the attribute's stays as it was, and the message line says what it takes. Without the setting the values
  are read-only, and a double click inserts the file as it does elsewhere.
- **Shuffle Results** (p. 779). Shuffle Results, the icon beside Settings, shows the rows in a random order, another
  one each time it goes on, the first one of a run too, and in the library's order again when it goes off. What comes
  in while it is on is shuffled too, and what was selected stays selected, also where the new order moves it.
- **Show in File Explorer and Delete** (p. 779). The rows' context menu shows the one selected file in the system's file
  manager, the way the start screen's Show in File Explorer does. Delete turns the selected files into the question of
  `resources/ui/media-delete.rml`, which names them; OK deletes them from the disk for good through
  `mediaLibrary.deleteFiles` and they go from the library and the results with the attributes they were given. Only the
  regular files of the types that the library lists go: a folder stays, empty or not, and so does any other file on the
  disk, and every file is named in the dialog as one that couldn't be deleted. A file that the open project uses stays
  too, since the engine opens audio files so that they can be deleted while they play, and the dialog says that the
  project uses it: as `media.emptyTrash` keeps such files, the project doesn't lose its audio. The library announces the
  deletion whenever a file went, so that a folder that it doesn't scan loses the file from its results too, as in the
  File Browser. Cancel and Escape keep every file. A folder row leaves both items off, as does a file that isn't the
  only one selected for Show in File Explorer.
- **Rating filter** (p. 781). The Rating Filter list in the Filters section shows the files that have at least as many
  stars as it says, or all of them; Reset Filter clears it with the other filters. The reference has it in its browser
  window only (p. 781), where our browser window is the same rack, as with the logical filter.
- **Settings** (p. 807). Settings above the results, beside Set up Result Columns, holds how the media browser shows
  and scans its files, in the user setting `ui.mediaSettings`: Show File Extensions in Results List, on unless the user
  turns it off, which leaves the extension out of the row's name; Allow Editing in Results List, off until the user
  turns it on (Editing values in the results); Hide Folders That Are Not Scanned, off until the user turns it on, which
  leaves out of the File Browser the folders that no scan covers, those that a scan around them covers staying, and a
  folder that a folder of the library's is in, which is the way to a scanned folder that isn't a favorite; and
  Scan Unknown File Types, off at first, which makes every scan that the rack starts, of a folder or all of them, and
  the one that Add Favorite starts, try the files whose extension names no media type (`mediaLibrary.scan`'s
  `unknownTypes`, [media-library.md](media-library.md)).
- **A waiting scan** (p. 807). A scan asks before each file, while it walks a folder and while it reads it, and waits
  while the transport plays or records, so that playback and recording never read the disk with it. The message line
  says so (`mediaRack.scanWaiting`) until `job.progress` tells that it goes on, where Scanning for media files... comes
  back.
- **A low rack** (the right zone, at 150 % in a small window, is 337 dp tall and 240 dp wide, where the toolbars wrap
  into more rows than fit). Set up Result Columns, Settings and Shuffle Results share the search field's row, and the
  toolbars, the filters and the message above the results scroll (`.media-controls`) in the room that the results and
  the previewer leave: a rack of any height keeps a row of the results, the whole waveform and Play, and what doesn't
  fit is reached by scrolling it. The results keep a least height of 24 dp (`listview.media-list`) and the previewer its
  own room, since a previewer cut at the bottom can't be used.
- **Logical filter** (pp. 791-793). Logical in the Filters section replaces the attribute lists by filter lines, of
  which there is at least one and at most seven: each names what it looks at (Any Attribute by default, or one of the
  attributes that `mediaLibrary.get` lists, the user's own too), how it compares it and the value, with a second field
  for in range; + adds a line after it and - takes it away, and at seven lines + and at one line - are switched off,
  where they would do nothing. A yes-and-no attribute's value is a list of Yes and No, which the line sends as true or
  false, as the dialog has it (p. 800); any other attribute's value is a field. The engine's `mediaLibrary.search`
  takes the lines as its `logical`, and a file must fit every one of them; a line with nothing typed in it yet doesn't
  count. Any Attribute looks at the name and the attributes of the file, as the text search does, and not at the length,
  size, sample rate and channels that its row shows: a line names one of those to compare it. The attribute lists don't
  filter while Logical is on, though they keep what was chosen for when it goes off again. The reference has it in its
  browser window only (p. 791), where our browser window is the same rack.
- **Favorites and folders.** Add Favorite asks for the name that the favorite takes
  (`resources/ui/media-favorite.rml`, p. 771), which starts as the folder's own, and adds the folder under it with
  `mediaLibrary.addFavorite`, which scans it; an empty name is refused, and Cancel and Escape add nothing. It takes the
  selected folder of the File Browser, else the one it shows, or from the system's dialog on the other pages. A favorite
  is a tile that opens its files, and Remove Favorite is in its context menu. In the File Browser a double click opens a
  folder, Up the one around it, and Scan Folder turns the scan of the selected folder, or of the one shown, on or off;
  it is disabled for a folder inside a scanned one, which is scanned with it. A folder's row has Add Favorite and Rescan
  Folder in its context menu, and both are off for a file's row: Rescan Folder scans that folder again, as Refresh Views
  does (p. 777), and it is off too for a folder that is neither scanned nor in a scanned folder, since Refresh Views is
  for the folders that were scanned before. Folders that are scanned have the state class `.scanned`, and Hide Folders
  That Are Not Scanned leaves the others out (Settings). Rescan, on the Favorites page, scans all folders again, and the
  message line counts the folders it shows.
- **Context menu.** It works on the selected rows; a right click on a row that isn't selected selects it alone.
- **Attributes.** Edit Attributes in the rows' context menu opens `resources/ui/media-attributes.rml` for the selected
  files that the library knows, with the values they share. OK sets those that the user changed. The user's own
  attributes have a row each below the others (p. 800), a text field, a number field or Yes and No, and their names as
  the user gave them: the dialog reads them from the library (`mediaLibrary.get`), so a name may hold any text, a colon
  or a comma too. What they are and what their values are is in [media-library.md](media-library.md).
- **Previewer** (pp. 783-785). Preview plays the selected audio file with `audition.start` and its `file` parameter
  ([audition.md](audition.md)), without adding it to the project, and the waveform above the controls shows the file
  from a background `audioFile.peaks` job, whose answer comes with `job.finished`; a request for a file that is no
  longer selected is cancelled. A drag on the waveform selects a range, with handles at its edges; Preview then plays
  only that range, as `position` and `end`. Loop repeats the preview, Auto Play plays each file once it is selected,
  and the Preview Level slider sets the level of the next preview and, while one plays, changes what plays through
  `audition.setLevel` without restarting it, ramping over a block. Wait for Project Play starts the preview when the
  transport starts playing and stops it when it stops, and ignores other transport changes. Link to Project Tempo
  plays the file stretched from its own tempo (the `tempo` attribute the library has for it; without one the engine
  uses the project's at the cursor) to the project tempo at the cursor (`linkTempo`, and `fileTempo` when the file has
  one), and selection ranges don't apply then. Transpose by Semitones shifts the pitch (`transpose`), and Half Speed
  and Double Speed stretch the time at half or double the speed keeping the pitch (`speed` with `keepPitch`); the
  engine's `speed` without it is tape-style for Tapemachine Style. A loop of slices (.rx2, .rex, .rcy) plays its
  slices at the loop's own tempo, where the import places them; the tempo options don't apply to it. Space does as
  Preview in the list, while the user setting `transport.playbackToggleLocalPreview` is on. All of them are the user
  setting `ui.mediaPreview`.
- **Into the project** (pp. 769-770, 801-802). A double click, Enter or Insert into Project puts audio files, MIDI
  files and MIDI loops (.midiloop, read as MIDI) onto new tracks at the project cursor, adds a track with the
  instrument, an effect track with the effect, or the preset's tracks. The other library types that the preset pages
  and folders show, such as plug-in, strip and FX chain preset files, patterns and projects, can't be loaded yet: their
  rows disable Insert into Project and dragging, and a double click says so in the message line. Files dragged out are
  dropped as files from the system's file manager are ([file-import.md](file-import.md)), so tracks, the sampler panel
  and drum pads take them. Files the media library tags as drums or effects start with Global Transpose Independent
  (p. 421, [transpose.md](transpose.md)). An instrument dropped on the track list or the event display makes a track;
  an effect makes an effect track on the track list or below the tracks, and an insert on a track's lane; a track
  preset dropped on a track gives that track its sound, elsewhere it adds its tracks. On the inspector, an instrument
  dropped on an instrument track exchanges the track's instrument (`channel.set` `instrument`), a track preset gives
  the shown track its sound (`track.loadPreset`), and an effect dropped on the Inserts or Sends section becomes an
  insert (`plugin.insert`). A mixer strip's Inserts and Sends sections take effects as inserts too, in the lower zone's
  mixer, in a mixer window and in the channel settings window; an FX chain preset dropped on the Inserts section of the
  inspector or a mixer strip replaces the channel's inserts (`channel.loadFxChainPreset`, p. 803), and a strip or
  equalizer preset's file dropped on the Strip or Equalizer section gives the channel that one (`channel.loadStripPreset`
  and `channel.loadEqPreset` with its `path`, #3370). An effect track with
  its effect is one undo step. Why the engine refused something shows in the dialog of failed imports.

## Not yet

In #196: pausing the preview, Link to Transpose Track, Transpose to Root Key, Tapemachine Style, a preview that starts
in sync with the project, Musical Mode for a file inserted with Link to Project Tempo on, and inserting only the
selected range (pp. 784-785); previews of MIDI files, MIDI loops, presets and patterns (pp. 785-790), which need an
instrument to play them through; plug-in presets dropped on the Inserts section of the inspector (p. 802), which the
engine can't load yet; pictures of plugins (pp. 771-772); sorting by collection
folder, category or vendor (p. 766); moving a file to another folder by dragging its row onto one, and columns that the
user reorders or makes wider (pp. 778-779); taking single subfolders out of a scan (p. 776); filter lines that name
several attributes at once, where a line of ours takes one and the reference's Select Filter Attributes takes more
(p. 792); is empty with Any Attribute, which finds no file, since a file always has a name; the browser window's own
layout with the attribute inspector where the user defines attributes and picks the ones it shows (pp. 772-800); and the
settings of p. 807 that are left, Show Only Selected Folder and Scan Folders Only When the Browser Is Open.

## Checks

`tests/mediarack_ui_tests.cpp` drives the rack in the app's UI: the pages, search and filters, favorites, the attributes
dialog, the context menu's selection, the file browser, its search and its scans, Back and Forward walking the places
that the rack was at, with a page, a folder and Up, and a new place dropping what Forward would have shown, the name
that Add Favorite asks for with Cancel, an empty name and a name of the user's own that the Favorites page shows, a
folder's row with Add Favorite and Rescan Folder and both of them off for a file's row, Rescan Folder off for a folder
that no scan covers, and the file that Rescan Folder brings in, the folders that no scan covers hidden and back, and the
folders around a scanned one kept, a scan that the setting makes read the files whose extension names no media type, the
message that says a scan waits for the transport, previews by hand, with Space and on selection, the previewer's
waveform, selection range, its handles at any UI scale and a drag released outside it, its speed, transpose, tempo-link,
level and wait-for-play options, dropping a waveform request for a file no longer selected, the logical filter's lines
with Any Attribute, an attribute, at least, in range and its upper limit, adding and taking away lines, Reset Filter, an
attribute filter that Logical hides and gives back, an attribute the user defined and took away again, a yes-and-no
attribute's choice of Yes and No and the value the field shows once a text attribute takes the line, the result columns
that show by default and the values they show, that the defaults fit the rack's width beside a long name, a column of a
user attribute whose name is a quote, a slash and a space, and that the titles go with the rows when those scroll
sideways to a column that doesn't fit, one turned on from the menu and kept in `ui.mediaColumns`, a number attribute's
decimals and a user attribute where a file's flag would show, the buttons and the titles that Loops & Samples and the
File Browser have and the other pages don't, that a rack of 337 dp at 150 % still shows a row of the results, the whole
waveform and Play on both of those pages while the controls above them scroll to the rest, the rows of the pages that
don't list the library staying while another client changes it, Select None, Use Defaults and All Available, the columns
of one media type and of all of them, what another client saves to `ui.mediaColumns`, the rating filter at three stars
and at five, Reset Filter, the file extensions shown and left out with `ui.mediaSettings`, Shuffle Results and the
library's order again with it off, and that a shuffle keeps the row that was selected, Show in File Explorer of the
selected file and the item switched off for a folder, Delete after the question and with Cancel, that an empty folder
and a text file stay with the dialog naming them, that a file the open project uses stays and the dialog says so, and
that the File Browser loses the file of a folder that isn't scanned, a value typed in the results list with Allow
Editing in Results List on and read-only with it off, a word typed letter by letter, which sends nothing before Enter, a
number that keeps its precision and text after it that is refused, a value that Escape takes back, one that leaving the
field sends, a value of a user attribute, and a scan that moves the rows, which keeps the field and what it holds with
its file while both files keep their attributes, the Presets and User Presets pages with their files and the FX chain
preset loaded from one, the Loops & Samples page's types, inserting MIDI loops and refusing the other types, inserting
and dropping files, instruments, effects and track presets with their undo steps, dropping instruments, effects, FX
chain presets and track presets onto the inspector, effects and FX chain presets onto the Inserts and Sends sections of
a mixer window, the channel settings window and the lower zone's mixer, across windows with known window positions and
as on native Wayland, from a docked and a floating rack, a mixer window overlapping the track list or minimized over it,
the window that F5 opens and a drag from it into the project, and the pseudo-localization of the rack and its dialog.
`tests/rexfile_tests.cpp` checks that a loop of slices previews as its slices at its own tempo, and the previewer's
speed with and without kept pitch, transpose, tempo link at the cursor, and live level ramp on other files;
`tests/peaks_tests.cpp` checks `audioFile.peaks`, including long files and a cancelled job.
