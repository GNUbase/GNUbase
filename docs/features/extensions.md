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
| `extension.openEditor` | Opens the plug-in's editor. As a job; `extension.editorOpened` follows | pp. 707-708 |
| `extension.closeEditor` | Closes it; `extension.editorClosed` follows, also when the user closes the window | |
| `clip.makeProcessingPermanent` | Makes the edits permanent, with the processes before them | pp. 705, 707 |

The plug-ins that can be extensions are those of `plugins.get` whose features have `ara:supported`. With `event` and
`sharedCopies: newVersion`, only that event's audio changes, as for the other processes.

## The editor

`extension.openEditor` makes an instance of the plug-in of its own, which lives until its editor closes
(`ExtensionEditors`, `src/engine/document/extensions.h`); the clip keeps playing its file. When the plug-in reports an
edit, the job `extension.edit` fetches its edits and renders the clip with them in another instance, and
`clip.applyProcessing` brings both into the project as one undo step. Edits that come meanwhile are the next job's. If
the clip changed otherwise during the job, or a lock or a frozen track refuses the edit, the job fails and the project
stays as it is, until the next edit. Undo and redo give the open plug-in the edits back that the project then has. The
editor closes with its window, when the extension or its clip goes, and when another project opens. It also closes when
its plug-in fails, such as in a crash: the edits since the last job are lost then, and the next `extension.openEditor`
starts the plug-in again with the project's. A plug-in that doesn't take the project's edits, such as those of a newer
version, gets no editor, as it would save the clip without them.

The engine announces closed editors after every command (`ExtensionEditors::announceClosed`), so before another editor
of the clip can open, and the jobs name the plug-in instance they are for: what comes late from a closed editor never
ends the next one.

If the extension follows other processes, their result is rendered again into a temporary file for the editor, which the
project doesn't keep.

## The plug-in API and ARA

Extensions are plug-ins with the wrapper extension `plugin::RandomAccess` ([plugin-api.md](../plugin-api.md)):
`openAudioSource` gives the plug-in a WAV or other audio file, which its host process reads itself, so no audio crosses
to it. From then on the plug-in plays the edited audio at the transport's position, its `State` is its edits of the file,
and `HostState::markStateDirty` says that they changed. A move to another host process opens the file there again.

The engine knows nothing of ARA: `pluginhost::ara::Document` (`src/pluginhost/ara`) is the host's side of it in the host
process, for the CLAP and the VST3 adapter. It makes a document with one audio source, one modification and one playback
region from the project's start, binds the plug-in's instance to it in all three roles, and answers what the plug-in
asks: samples of the file, archives and change notifications. GNUbase therefore doesn't use a proxy for the ARA API
itself between the processes: the ARA SDK's releases have none so far, and the engine would talk to a plug-in format
directly.

The ARA SDK's interfaces and dispatch classes are submodules, `ext/ara/ARA_API` and `ext/ara/ARA_Library`.

## In the UI

Audio > Extensions works on the selected audio events, like Audio > Processes (`src/app/appextensions.cpp`):

- An item for each installed extension (`ui::ExtensionsMenu`) activates it for the events and opens its editor. An event
  whose clip others play too gets a new version of it, so that only the selected events change.
- Open Extension Editor, Make Extension Permanent and Remove Extension from Selected Events, with the key commands
  `audio.openExtension`, `audio.makeExtensionPermanent` and `audio.removeExtension`.

An event with an extension has a mark in its upper right corner. A failed edit shows why in a dialog.

## Tests

- `tests/randomaccess_tests.cpp`: the ARA test plug-in ([README](../../tests/plugins/README.md)) through both adapters,
  in the test process and in host processes: opening, editing, saving, restoring and playing a file, a move to another
  process. The plug-in's ARA library checks every call of the host.
- `tests/extensions_tests.cpp`: the commands, with edits in the editor, undo and redo, processes before the extension (a
  plug-in effect's process among them), shared clips, saving and opening the project with and without the plug-in, and
  making the edits permanent; edits that a lock or a frozen track refuses, or that come during a job; an editor opened
  right after another one of the clip, after a crash, or for edits the plug-in doesn't take. An extension receives the
  full output of a length-changing process and preserves its new length when applied, edited or removed.
- `tests/extensions_ui_tests.cpp`: the menu and the mark.

## Not yet

- Extensions of whole audio tracks, which later events of the track get too (pp. 706-707).
- The editor in the lower zone, with Add Event and Remove Event, the info line's Extension field and the Inspector's
  Select Extension (pp. 703-708): plug-in editors are windows of their own so far
  ([plugin-editor-windows.md](plugin-editor-windows.md), which also says on which systems they open).
- Tempo, chords and other musical content for the plug-in, playback control from its editor, and hearing it play there.
- Several clips in one document, for plug-ins that edit them together.
- Extensions in the event's context menu (pp. 703-705).
- The question whether to bounce the audio when an event with an extension is dragged to another track (p. 707).
