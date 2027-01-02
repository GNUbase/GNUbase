# Keys an editor didn't handle (#69)

While a plug-in's editor has the keyboard focus, its keys go to the plug-in host process, so without forwarding the
space bar wouldn't start playback ([plugin-api.md](../plugin-api.md), "Key commands"). A plug-in tells its host about
a key press or release it didn't handle through `HostGui::guiKeyUnhandled`, a `KeyEvent` with the USB HID scancode
SDL uses, the character, the modifiers (Shift 1, Control 2, Alt 4, Command 8), `down` and `repeat`.

## Finding them on Windows

A plug-in's views get their keys from the host process's message loop, which looks at each one first
(`pluginhost::EditorFrames::pump`):

- It asks the view with the focus which keys it wants, as Windows' dialogs do (`WM_GETDLGCODE`). A text field wants them
  all, and so do the views of common plug-in frameworks, which send the keys they didn't use on to their parent
  window: the frame. GNUbase gets each key that arrives there.
- GNUbase gets every key of a view that doesn't want them. The view gets it as well, since it may use it without saying
  so, except for keys with Alt, which Windows would take for the keys of a menu.
- The frame's menu doesn't open with Alt or Alt+Space, as its loop would take the next key: GNUbase's commands with Alt
  leave the keyboard to the editor.
- Modifiers alone and Alt+F4, which closes the frame, stay in the host process. GNUbase gets a key's release only if it
  got the press, and when another window becomes the active one, the releases of the keys that are still down, with
  their characters, so that a held command such as Forward ends.
- The scancode comes from the key's place on the keyboard, and the character is the one on the key in the keyboard's
  layout, without the modifiers.

The host process needs no list of the keys that are bound to commands: GNUbase ignores the others. VST3's
`IPlugView::onKeyDown` isn't called, since a VST3 view on Windows gets its keys from the message loop too, and would get
them twice. A floating editor has no frame of the host process: the host process puts its window procedure in front of
the windows the plug-in makes on its main thread while it creates or shows the editor, so it sees what Windows sends
straight to a window too, and forwards their unhandled keys. Keys of a window that a plug-in opens besides its editor
stay there.

## Finding them on X11

The X server sends a key to the window with the focus, or to a window in it that the mouse pointer is over, but never on
to the parent of the window with the focus. So the frame keeps the focus while no program selects keys of the plug-in's
view, and passes the keys it gets to Kuhbeat. It looks when it gets the focus, and gives the focus to a view whose keys
are selected. Such a view gets them all: X11 has no way for it to say which ones it didn't use. The frame doesn't see
keys that are selected through the X Input Extension.

The scancode comes from the X server's keycode, which is Linux' own (evdev) plus 8, and the character is the first one
on the key in the active layout, for Latin-1 and the keys whose symbol names a Unicode character. A key that repeats
sends only presses. When the focus leaves the frame and its view, the keys that are down are released, as on Windows.
Keys of floating editors stay in the plug-in: their windows select their keys.

## Finding them on macOS

A key that a plug-in's view doesn't use travels up the responder chain and arrives at the frame, which passes it to
Kuhbeat. With Command, AppKit offers a key to the views as a key equivalent first and sends it like every other key if
none takes it, so a view that reads its keys in `keyDown:` only keeps those with Command too. AppKit tells no window of
a key's release while Command is down: the host process's event loop passes it to the window itself. The scancode comes
from the key's virtual key code, which is its place on the keyboard, except that an ISO keyboard has the codes of the
key under Escape and the one next to the left Shift swapped, which is undone as SDL does it. The character is the one
on the key in the active layout; keys such as Return, the arrows and F1 have none. When another window gets the keys, those that are down are released, as on Windows. For the windows of a
floating editor the host process puts a responder of its own at the end of their chain, where a key arrives that
neither their views nor the window itself use.

## Across processes

In a plug-in host process the stub keeps the keys in order, at most 64 until its next idle pass, and sends each as a
`Notify` message of notification `GuiKeyUnhandled` (13): the scancode is the `detail`, and `extra` is `packKey`'s
value, the character in the low 21 bits, then the modifiers (4 bits), `down` and `repeat`. Keys are not coalesced like
a resize. The engine's `RemotePlugin` keeps them in order too, up to 64, and `refresh` hands them one by one to the
engine's `HostGui`. An older engine ignores the notification (notifications of a newer minor version are ignored).

## In the engine

The engine's `HostGui::guiKeyUnhandled` ignores a key while its slot has no open editor, and otherwise announces
`plugin.editorKey` with the `slot`, `scancode`, `character`, `modifiers`, `down` and `repeat` of the key, like the other
editor events. The app runs GNUbase's key commands for it: it turns the event into a `KeyPress` with
`ui::editorKeyPress`, the key following a character that has a key of its own, except that keypad keys keep their
keypad key and control characters have none, and the physical key otherwise; then it runs the command bound to it in
the project window (`KeyCommands::press`), or ends a held command on a release (`KeyCommands::released`), as if
GNUbase's window had the focus. MCP clients and scripts still see the events.

## Tests

- `tests/editorframes_tests.cpp` (`the keys an editor doesn't use reach the engine`, Windows): keys to a view that
  doesn't want them, one that uses them and ones that send them on to the frame, each once, the next key after one with
  Alt, and the release of a key that is down when another window becomes the active one. (`the keys a floating editor
  doesn't use reach the engine`): the same for a floating editor's own window and the view in it, whose keys a view
  sends on to that window with PostMessage or SendMessage, each once, with the activation and keys that Windows sends
  straight to the window. (`showing a floating editor again doesn't take another plugin's windows`): a window that
  another plugin of the host process opened meanwhile stays out when the editor shows again.
- `tests/editorframesx11_tests.cpp` (`the keys an editor doesn't use reach the engine on X11`): keys that the view
  doesn't select, sent by the X server's keyboard, with their characters, modifiers and repeats, which window has the
  focus, the releases when another window gets it, and that a view that selects keys keeps them.
- `tests/au_adapter_tests.mm` (`the keys an editor doesn't use reach the engine on macOS`): keys to a view that uses
  two of them, one with Command as a key equivalent and one in `keyDown:` only, with repeats, modifiers, releases, also
  while Command is down, and the release when another window gets the keys. (`the keys a CLAP or VST3 editor doesn't use
  reach the engine on macOS`): a key that the view of a CLAP and of a VST3 plug-in in their frame leaves. (`a floating
  editor's windows on macOS pass on their keys and hide while Kuhbeat is minimized`): one that a floating editor's leaves.
- `tests/pluginhost_tests.cpp` (`a key code on macOS is the key's place on ANSI and ISO keyboards`): the two codes that
  an ISO keyboard swaps, and others that it doesn't.
- `tests/pluginhost_tests.cpp` (`a key the editor didn't handle keeps every field through the notification's two
  values`): `packKey` and `unpackKey` keep the modifiers, `down`, `repeat` and the largest Unicode character.
- `tests/pluginhost_tests.cpp` (`a plugin's editor requests resize, show, hide and close its editor`): the test
  format's editor plug-in sends a key press and a key release with `repeat` in every hosting mode, and the engine
  announces `plugin.editorKey` with every field; a key sent while the editor is closed announces no
  `plugin.editorKey` within 100 ms.
- `tests/keycommands_tests.cpp` (`a plugin editor's key event maps to a key press for the key commands`): the scancode,
  character, modifiers and repeat become the key press the key map matches, with keypad keys keeping their keypad key
  and control characters following the physical key.
- `tests/inserts_ui_tests.cpp` (`key commands run for the keys a plugin editor didn't handle`): a hosted editor's Space
  key starts and stops playback through the engine's key commands.
