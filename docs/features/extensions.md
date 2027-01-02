# Extensions of audio clips (ARA 2)

An extension is a plug-in that edits an audio clip as a whole, such as a melody or a spectral editor, instead of
processing what plays through it (#185, reference manual pp. 703-709). Plug-ins offer this through ARA 2 (Audio Random
Access), on top of their CLAP or VST3 format. As every plug-in, they run in a plug-in host process.

Extensions require a native plug-in host. [Bridges](plugin-bridges.md) omit the ARA host and its audio-file library,
so CLAP and VST3 plug-ins that run in a bridge can be used as ordinary plug-ins.

## How it works

The extension is the last process of the clip's [offline processing](offline-processing.md), of the type `extension`,
with the settings `{plugin, name, state}`; `state` holds the plug-in's edits (base64). Its result is a rendered file, as
that of the other processes, so everything that plays, exports, saves, archives or undoes a clip works with it as it is:
the clip's fades, volume, warp and shared copies too, and the project plays without the plug-in. The processes from
before stay in front of it and come back when the extension is removed (p. 709); while it is there, `clip.addProcess`,
`clip.setProcess`, `clip.moveProcess` and `clip.removeProcess` refuse the clip, and so do the sample editor's edits.

| Command | What it does | Reference |
|---|---|---|
| `extension.set` | Gives a clip an extension, or another one, and renders the clip. As a job | pp. 703-704 |
| `extension.remove` | Takes it away with its edits. As a job | pp. 704-705 |
| `extension.setTrack` | Gives an audio track an extension, or takes it away. As a job | pp. 706-707 |
| `extension.makeTrackPermanent` | Makes the edits of a track's extension permanent, and takes it away | p. 707 |
| `extension.openEditor` | Opens the plug-in's editor, for one clip or for several. As a job; `extension.editorOpened` follows | pp. 707-708 |
| `extension.placeEditor` | Puts the open editor over an area of the desktop, or into a window of its own | pp. 707-708 |
| `extension.closeEditor` | Closes it; `extension.editorClosed` follows, also when the user closes the window | |
| `clip.makeProcessingPermanent` | Makes the edits permanent, with the processes before them | pp. 705, 707 |

The plug-ins that can be extensions are those of `plugins.get` whose features have `ara:supported`. With `event` and
`sharedCopies: newVersion`, only that event's audio changes, as for the other processes.

## Extensions of audio tracks

A track's extension (`Track::extension`, saved with the project) is that of every audio event on it, in all its
versions, but not of the events in audio parts (p. 706). `src/engine/document/trackextensions.cpp` keeps it so: after
every edit, `extendTrackClips` gives the extension to the clips of events that came to the track, such as recorded,
pasted, imported or moved ones, in the edit's own undo step. A clip that events elsewhere play too gets a new version. An
event that brings another extension of its own keeps that, also when the track's is removed; only another extension for
the track replaces it.

An extension nobody edited yet plays the audio as it is, so it renders nothing: the clip keeps its file, and the
extension's `state` is empty until the first edit. Only taking an edited extension away can render, for a clip with
other processes before it, so `extension.setTrack` is a job.

The extension can't be changed for one event of the track: `extension.set`, `extension.remove` and
`clip.makeProcessingPermanent` refuse it (p. 706). An event that leaves the track keeps the extension as its own, with
its edits; the UI then asks what to do with it (below).

## The editor

`extension.openEditor` makes an instance of the plug-in of its own, which lives until its editor closes
(`ExtensionEditors`, `src/engine/document/extensions.h`); the clip keeps playing its file. When the plug-in reports an
edit, the job `extension.edit` fetches its edits and renders the clip with them in another instance, and
`clip.applyProcessing` brings both into the project as one undo step. Edits that come meanwhile are the next job's. If
the clip changed otherwise during the job, or a lock or a frozen track refuses the edit, the job fails and the project
stays as it is, until the next edit. Undo and redo give the open plug-in the edits back that the project then has. The
editor closes with its window, when the extension or a clip of it goes, and when another project opens. It also closes when
its plug-in fails, such as in a crash: the edits since the last job are lost then, and the next `extension.openEditor`
starts the plug-in again with the project's. A plug-in that doesn't take the project's edits, such as those of a newer
version, gets no editor, as it would save the clip without them.

The engine announces closed editors after every command (`ExtensionEditors::announceClosed`), so before another editor
of the clip can open, and the jobs name the editor they are for: what comes late from a closed editor never
ends the next one.

The editor is a window of its plug-in host process. With `area`, `extension.openEditor` and `extension.placeEditor` put
it over a part of the desktop without a title bar or borders, which is how the lower zone shows it
([plugin-editor-windows.md](plugin-editor-windows.md#docked-editors)). On X11 the area also names the window it is in.
`extension.editorPressed` announces each mouse button that goes down in the editor. It opens at the UI scale times the
plug-in's own factor, which `plugin.setEditorScale` sets, as every plug-in's editor does.

### Several clips

With `events`, one editor has the clips of several audio events with the same extension, so that the plug-in can edit
them together. It sees each at its event's place in the project, and the edits stay each clip's own: an edit renders
only the clips it changed, all in one undo step, and a clip's edits are the same whether it is edited alone or with
others. A clip is in one editor at a time. Opening an editor for other clips closes those that have one of them, whose
last edits are saved first and reach the new editor as those of an undo do. The editor closes as soon as one of its
clips loses the extension.

### What the editor's plug-in hears and plays

While its editor is open, the plug-in runs in the audio engine (`ExtensionPreview`, `src/engine/audio`), so that it sees
where the transport is, and can show it. The edited audio plays from the clip's file, through its track, as soon as an
edit is rendered. So the editor's instance plays no clips itself, or they would be heard twice: it is only what ARA
calls an editor renderer. What it plays is what the plug-in wants heard while the user edits, such as the pitch of a
note that is dragged (p. 708), also while the transport is stopped. It goes to the main mix's outputs with the
[auditions](audition.md), past the tracks, and isn't in exports.

Blocks that the plug-in answers too late are only missing previews, as a plug-in may hold its audio up while it analyzes
a file: the audio thread waits for it a quarter of a block's period at most, so that the project plays on, and unlike an
insert effect's, late blocks never count as a hang, however long that takes. Without an audio device the plug-in stays
inactive.

If the extension follows other processes, their result is rendered again into a temporary file for the editor, which the
project doesn't keep.

## The plug-in API and ARA

Extensions are plug-ins with the wrapper extension `plugin::RandomAccess` ([plugin-api.md](../plugin-api.md)):
`openAudioSources` gives the plug-in WAV or other audio files, which its host process reads itself, so no audio crosses
to it. From then on its `State` is its edits of the files, and `HostState::markStateDirty` says that they changed. A move
to another host process opens the files there again. An instance to render has one file, whose edited audio it plays at
the transport's position. One for editing has the files of all the editor's clips and plays only previews. Its state has
the edits of each file apart (`plugin/sourceedits.h`).

`setMusicalContent` gives the plug-in the project's musical context, as ARA 2's content access controller does: the
tempo map, the bar signatures, the key signatures (the project's root key as a major key), the chord track's chords
(roots, basses and intervals in the circle of fifths, none for a muted chord track, and an undefined chord before a
first chord that isn't at the start) and static tuning at 440 Hz. The engine builds it from the project's tempo map
(each tempo point and one more a quarter note after the last, ramped tempo sections sampled in quarter notes),
signature map, root key and chord track, including Shift Chords. A chord that shifts before the project's start starts
at 0, where the last such chord counts. `MusicalContent::startSeconds` is the clip's place in the project, the start of
the event the editor was opened for, or of the first event that plays the clip, less its offset: the ARA host takes that
time off the tempo entries' seconds and adds it to the plug-in's position and cycle requests, while quarter positions
stay in project quarters. The engine takes it off the transport's position too. With several clips it is the place of
the first one, and `places` has those of all. The plug-in that renders the clip gets the content too, so its state starts out like the
editor's. While the editor is open, a change of that content, or of the event's place, reaches its plug-in again, but
what the plug-in reports about it isn't an edit. The plug-in asks for playback control, as ARA's playback controller
does, with `plugin::HostPlayback`: the host process passes its start, stop, position and cycle requests to the engine,
which runs the transport commands that follow them (reference manual p. 708).
The engine knows nothing of ARA: `pluginhost::ara::Document` (`src/pluginhost/ara`) is the host's side of it in the host
process, for the CLAP and the VST3 adapter. It makes a document with an audio source, a modification and a playback
region for each file, the first one at the start of its timeline, binds the plug-in's instance to it, and answers what
the plug-in asks: samples of the files, archives, change notifications and the musical context above. The instance has
all three roles of ARA 2, or for editing all but that of the playback renderer. Each file's edits are an archive of
their own (ARA's partial persistency), which names the file's id. When such edits go into a document that has the file
under another id, the plug-in maps it, and until the next edit the document gives back the edits it got, byte for byte,
so that the engine finds nothing new to save. What the plug-in keeps for a document as a whole is in each file's archive:
a new document takes it from the first file that has edits, and afterwards only when all files get edits at once, so that
undoing one clip's edit leaves it alone. GNUbase therefore doesn't use a
proxy for the ARA API itself between the processes: the ARA SDK's releases have none so far, and the engine would talk
to a plug-in format directly.

The ARA SDK's interfaces and dispatch classes are submodules, `ext/ara/ARA_API` and `ext/ara/ARA_Library`.

## In the UI

Audio > Extensions, and Extensions in the event display's context menu, work on the selected audio events, like Audio >
Processes (`src/app/appextensions.cpp`):

- An item for each installed extension (`ui::ExtensionsMenu`) activates it for the events and opens its editor. An event
  whose clip others play too gets a new version of it, so that only the selected events change. The engine decides that
  (`sharedCopies: newVersion`), as inactive track versions and sampler tracks count too. The events get it one after the
  other, and the editor opens when all have it: an edit in it would make the next event's job fail.
- Open Extension Editor, Make Extension Permanent and Remove Extension from Selected Events, with the key commands
  `audio.openExtension`, `audio.makeExtensionPermanent` and `audio.removeExtension`. Making it permanent changes the clip
  for every event that plays it (p. 705), unless the extension is also that of a track that plays the clip: then the
  selected event gets a new version.

An event with an extension has a mark in its upper right corner, a track with one before its name. A failed edit shows
why in a dialog.

- The info line's Extension field shows an audio event's extension and changes it for the selected events: No Extension,
  an installed one or Make Extension Permanent. It is disabled for an event that has its track's.
- The inspector's Extension in the Basics section is an audio track's Select Extension, with the same choices.
- The lower zone's Extension tab (`ui::ExtensionPanel`), which opens with an extension's editor, shows the editor of the
  first selected audio event that has an extension, along with the other selected events that have the same one, or else
  that of the events of the selected track. One editor is open at a time. While Add Event or Remove Event is on and the tab shows, selecting events in the project window gives
  them the extension or takes theirs away. Open in Separate Window makes the editor a window of its own, Open in Lower Zone puts it back.
  The Functions menu has User Interface Scaling and Allow Window to be Resized, what a plug-in's
  [editor header](plugin-editor-windows.md#header) has for an editor without a slot.
  While a menu, a dialog or another window shows in front of the panel, the window is minimized, or the panel doesn't
  show, the editor waits off the desktop. On X11 the editor is inside the window, so another window just covers it. When
  Kuhbeat runs natively on Wayland, no editor can be in the panel: it opens in a window of its own, which the panel says.
- After a drag of events from a track with an extension to one without, a question about these events follows (pp. 705,
  707): Yes makes the edits permanent, No removes the extension. Escape leaves the events their extension.

## Tests

- `tests/randomaccess_tests.cpp`: the ARA test plug-in ([README](../../tests/plugins/README.md)) through both adapters,
  in the test process and in host processes: opening, editing, saving, restoring and playing a file, reading the
  musical context and its changes, asking for playback control, and a move to another process. The plug-in's ARA
  library checks every call of the host. Also several files in one document, whose edits go into other documents and
  come back, and the previews of an instance for editing.
- `tests/extensions_tests.cpp`: the commands, with edits in the editor, undo and redo, processes before the extension (a
  plug-in effect's process among them), shared clips, saving and opening the project with and without the plug-in, and
  making the edits permanent; edits that a lock or a frozen track refuses, or that come during a job; an editor opened
  right after another one of the clip, after a crash, or for edits the plug-in doesn't take. An extension receives the
  full output of a length-changing process and preserves its new length when applied, edited or removed. Track
  extensions: later events, shared clips, parts, locks, saving, removing and making them permanent, and events that
  leave the track and come back. The musical context that an editor's plug-in receives and its changes, including the
  clip's place at its event, another event of the same clip taking over the open editor, tempos after the last tempo
  point, muted and shifted chords, and restoring edits that replace the content; that new content isn't an edit; and
  playback control that an editor asks for, which starts, locates, cycles and stops the transport, also with a range
  that starts before the project. One editor for several clips, with undo and redo, and after it an editor for some of
  them; and where the editor's plug-in sees the transport, and its previews in the device's output.
- `tests/extensions_ui_tests.cpp`: the menu and the mark, the info line, the inspector, the Extension tab with Add
  Event, Remove Event and Open in Separate Window, Add Event giving the extension to an event clicked while another
  one's job runs, the question after a drag, and the clips whose editor it opens for several selected events. On Linux
  the editor shows in the panel only where there is an X server, as in CI.
- `tests/editorframes_tests.cpp` (Windows), `tests/au_adapter_tests.mm` (macOS) and `tests/editorframesx11_tests.cpp`
  (X11): an editor's frame over an area and back in a window. `tests/macwindows_tests.mm`: which window is in front on macOS, so that the editor goes away under
  it.

## Not yet

- The editor in the lower zone while Kuhbeat runs natively on Wayland: there it opens in a window of its own, and the
  Extension tab says so ([plugin-editor-windows.md](plugin-editor-windows.md#docked-editors)).
- Commercial ARA plug-ins: only the ARA test plug-in was tried so far.
