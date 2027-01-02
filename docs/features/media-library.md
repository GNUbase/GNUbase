# Media library

The media library (#196, reference manual pp. 761-807) is the database behind the
[media rack](media-rack.md): the media files in the folders that the user had scanned, with their attributes. It
belongs to the user, not to a project. The code is `src/engine/media/medialibrary.{h,cpp}`; the `mediaLibrary.*`
commands are all of it, so MCP and Lua can scan, search and tag files as the rack does.

## Folders and scans

- `mediaLibrary.scan` with `folder` scans a folder with its subfolders and keeps it among the library's folders; one
  inside a folder that is scanned already is only scanned again, and a new one takes the place of those inside it.
  Without `folder` it scans all of them again (Refresh Views, p. 777). It returns a job
  ([architecture.md](../architecture.md)): a second scan of the same folders returns the one that runs. The job finds
  the media files by their extensions, reads the length, sample rate and channels of audio files (REX loops included)
  and the length and first tempo of MIDI files and MIDI loops, and leaves out hidden files and folders (names that
  begin with a dot, among them the `._` files that macOS writes on foreign drives) and files that can't be read or
  whose names aren't valid text (Linux allows any bytes, Windows invalid UTF-16), which its result counts as
  `unreadable`. Files whose size and modification time are the library's aren't opened again. With `unknownTypes`
  (Scan Unknown File Types, p. 807) a file whose extension names no media type is tried as audio and then as MIDI,
  and only what can be read joins the library, as `audio` or `midi`; a file that can't be recognized is left out
  without counting as `unreadable`. `mediaLibrary.addFavorite` takes the option too.
- A scan never reads a folder while the transport plays, counts in or records, as the reference doesn't (p. 807): it asks
  before each file, while it walks the folders and while it reads them, and waits for the transport to stop. Its
  `waiting` in `job.get` and `job.list`, whose `detail` names what it waits for, says so each time until it goes on. A
  scan that runs while nothing plays goes on at once. `Engine::transportRunning` is where it looks, without a command and
  without waiting.
- `midifile::load` reads a whole file, so a scan looks at the first twelve bytes of a file whose extension names no media
  type before it: `MThd`, or `RIFF` with the form type `RMID`, as `midifile::read` takes a MIDI file in a RIFF container.
  A disk image, a video or a SoundFont of a gigabyte or more that lies in a scanned folder is left alone instead of
  filling the memory.
- The library changes once the scan is done, in one step, through the engine-internal command `mediaLibrary.finishScan`,
  which emits `mediaLibrary.changed`. A cancelled scan changes nothing, and a folder taken out meanwhile brings no files.
- On Windows, where the case of letters doesn't tell files apart, a file keeps the path it was first found under, however
  the folder is spelled in a later scan (`Paths`, which folds ASCII letters).
- A file leaves the library only when a scan of its folder finds it gone. The files of a folder or drive that isn't
  there now stay, with their attributes. A changed file keeps the attributes the user gave it.
- `mediaLibrary.removeFolder` takes one of the library's folders out with its files and their attributes; the disk stays
  as it is.
- `mediaLibrary.deleteFiles` deletes media files from the disk for good, as Delete in the results list does (p. 779),
  and takes them out of the library with the attributes they were given. A file that the library doesn't know goes too,
  and one that isn't there any more counts as deleted. A file that can't be removed, such as a folder's own path, stays
  with what the library has of it and comes back in `failed`, as does one that can't be looked at, for example in a
  folder without access.
- `mediaLibrary.addFavorite` (pp. 770-771) keeps a folder under a name and scans it, `mediaLibrary.removeFavorite`
  forgets the favorite but keeps the folder scanned. `mediaLibrary.get` lists the folders and favorites.
- `mediaLibrary.browse` shows what a folder on the disk holds, scanned or not, and without `folder` where to start: the
  favorites, the user's own folder and the drives (Windows) or the root folder and where drives are mounted. Its `text`
  searches the folders' names and the files as `mediaLibrary.search` does, before `limit` cuts them. `within` tells the
  folders that are scanned with one around them, which `mediaLibrary.removeFolder` doesn't take, from the library's own,
  and `containsScanned` whether a folder of the library's is the folder or in it, which is how the File Browser leads to
  a scanned folder that isn't a favorite.

## Attributes

`mediaLibrary.setAttributes` gives files `category`, `subCategory`, `style`, `subStyle`, `character`, `key`,
`author` and `comment` as text, a `rating` from 1 to 5 and a `tempo` in BPM (pp. 796-798); null or an empty text takes
one away. The names are those that sound presets have attributes under (`instrument.savePreset`). They are kept in the
library, not written into the files. A MIDI file shows its own first tempo until the user gives it another. An audio
event that `audioFile.import` makes from a file tagged as drums or effects by its `category` or `subCategory` (a word
that starts with drum, percussion or effect, or is FX or SFX, except chromatic percussion) starts with Global
Transpose Independent (p. 421, [transpose.md](transpose.md)).

`mediaLibrary.addUserAttribute` defines an attribute of the user's own (p. 800) with a name that no attribute of the
library's has yet and whether its values are `text`, `number` or `boolean`; `mediaLibrary.removeUserAttribute` takes it
away with the values the files have of it. `mediaLibrary.setAttributes`' `user` sets their values by name, of the
attribute's type, and null or an empty text takes one away; the library's own attributes come in `attributes`, as
before. The definitions are kept with the files in `medialibrary.json`, so every Kuhbeat reads them.
`mediaLibrary.get`'s `attributes` lists what a search can name, each with its type and the group the Attribute
Inspector shows it in: `media` (name, type, length, size, sampleRate, channels), `musical` (category, subCategory,
style, subStyle, character, key, rating, tempo), `file` (author, comment) and `user` for the ones the user defined.

## Search

`mediaLibrary.search` returns the files that fit, sorted by name, at most `limit` of `total`:

- `text` (pp. 782-783, `TextSearch`) looks at the file's name and its attributes, in any case (ASCII letters). Words
  must all be there, as parts of words too; `and` or `+`, `or` or a comma, `not` or `-`, parentheses, and quotation marks
  around several words or a name with a hyphen. `and` binds before `or`. An operator without anything after it doesn't
  count, so that a search works while it is typed.
- `folder`, `types` and `filters`, each an attribute with the values that fit (the Attribute Filter, pp. 793-794): files
  must fit every filter with one of its values. `types` are the media types of the Show Media Types selector (p. 781),
  all of them by default: `audio`, `midi`, `midiloop`, `pattern`, `trackpreset`, `pluginpreset` (with the equalizer presets, p. 781), `strippreset`,
  `fxchainpreset`, `video` and `project`, by the extensions in `medialibrary.cpp`. Audio and MIDI files and loops are
  read for their length; video files are listed even when they can't be read (without a length, with `movie` when they
  have audio GNUbase can play); the preset, pattern and project files are listed without their content being read.
- `rating` is the Rating Filter (p. 781): the files whose `rating` attribute has at least as many stars, and files
  without one fit none. The rack sends the stars that its Rating Filter list shows.
- `count` names attributes whose values the result counts in `counts`, for the filter's columns: what the text, the
  folder, the types and the other attributes' filters leave, so that further values of a filtered attribute can be seen.
- `logical` is the logical filter (pp. 791-793): up to seven lines, each with the `attributes` it looks at, or the
  file's name and its attributes without any, an `operator`, a `value` and, for `inRange`, a `to`. A file must fit
  every line. `contains` and `omits` look for a text or a number as part of the value, in any case, `matchesWords` for
  all the words of it, which are the ASCII letters, the digits and the letters of every other script, `equals` for the
  whole value, with the file's extension for its name, `atLeast`, `atMost` and `inRange` compare numbers, and `isEmpty`
  finds the files that have no value of the attribute. `matches` takes the text search's operators and quotation marks.
  Several attributes in a line match either one of them, and a line with nothing typed in it yet, as while the user
  types, doesn't count: neither does one whose value has no word for `matchesWords`, such as `-`. Without an attribute,
  a line looks at the name and the attributes only, as the text search does, and not at the length, the size, the
  sample rate and the channels of the file's row, which it names to compare them.
- An attribute that `filters`, `count` or `logical` names must be one that `mediaLibrary.get` lists; another one is a
  mistake of the client, not an empty result.

## Where it is kept

In `medialibrary.json` in the settings folder, a versioned `settings::Store` as the other libraries ([settings.md](settings.md)),
which several GNUbase processes can share. The file is written whole after each change and a search goes through all
files, which is quick enough for some ten thousand; a much larger library needs a real database.

## Not yet

In #196: attributes written into the files and read from them, with write protection and pending tags (p. 799); volume
databases on external drives (pp. 804-806); the media browser's other settings (pp. 806-807).

## Checks

`tests/medialibrary_tests.cpp`: text searches with every operator, half typed ones too; which tags name drums or
effects by their words; scans of new, changed, removed, hidden and unreadable files and names that aren't valid text,
the library read again by another engine; a folder spelled in another case; a folder that isn't there; folders inside
each other, taken out, also while they are scanned, and a cancelled scan (`test::HeldJob`); searches by text, folder,
type and attributes with their counts and limit, and the rating filter with its stars; attributes set and taken away,
all or none; favorites and browsing; deleting files from the disk and from the library, a file that is gone already and
one that can't be removed; the media types of p. 781 beside audio and MIDI files, in a search and in browsing; the
logical filter's operators, Any Attribute and the numbers it leaves to the lines that name them, words of other scripts
and a value without one, several attributes in a line, its seven lines and the mistakes it refuses; the attributes the
user defines, a name with a colon and a comma, one of sixty letters, the values by type, the searches that find them,
and taking one away with its values; a scan that waits while the transport plays, reads the folders once it stops and
waits for a recording too, and one that is held at a file and waits when the transport starts while it reads; the files
whose extension names no media type, which only a scan asked to try them reads, as audio and as MIDI, and which a text
file isn't, and a disk image of 64 GiB with a header of its own that a scan leaves alone instead of reading it through;
a folder that a scanned one is in, which `mediaLibrary.browse` says in `containsScanned`.
