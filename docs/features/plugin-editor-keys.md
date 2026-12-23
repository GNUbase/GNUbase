# Keys an editor didn't handle (#69)

While a plug-in's editor has the keyboard focus, its keys go to the plug-in host process, so without forwarding the
space bar wouldn't start playback ([plugin-api.md](../plugin-api.md), "Key commands"). A plug-in tells its host about
a key press or release it didn't handle through `HostGui::guiKeyUnhandled`, a `KeyEvent` with the USB HID scancode
SDL uses, the character, the modifiers (Shift 1, Control 2, Alt 4, Command 8), `down` and `repeat`.

## Across processes

In a plug-in host process the stub keeps the keys in order, at most 64 until its next idle pass, and sends each as a
`Notify` message of notification `GuiKeyUnhandled` (13): the scancode is the `detail`, and `extra` is `packKey`'s
value, the character in the low 21 bits, then the modifiers (4 bits), `down` and `repeat`. Keys are not coalesced like
a resize. The engine's `RemotePlugin` keeps them in order too, up to 64, and `refresh` hands them one by one to the
engine's `HostGui`. An older engine ignores the notification (notifications of a newer minor version are ignored).

## In the engine

The engine's `HostGui::guiKeyUnhandled` ignores a key while its slot has no open editor, and otherwise announces
`plugin.editorKey` with the `slot`, `scancode`, `character`, `modifiers`, `down` and `repeat` of the key, like the other
editor events. A receiver that runs GNUbase's key commands for it is the app's job (#69); until then MCP
clients and scripts see the events.

## Tests

- `tests/pluginhost_tests.cpp` (`a key the editor didn't handle keeps every field through the notification's two
  values`): `packKey` and `unpackKey` keep the modifiers, `down`, `repeat` and the largest Unicode character.
- `tests/pluginhost_tests.cpp` (`a plugin's editor requests resize, show, hide and close its editor`): the test
  format's editor plug-in sends a key press and a key release with `repeat` in every hosting mode, and the engine
  announces `plugin.editorKey` with every field; a key sent while the editor is closed announces no
  `plugin.editorKey` within 100 ms.

## Not yet

- The app running the key command bound to a `plugin.editorKey` (a `KeyPress` for the window), and the host process's
  own event loop that finds the keys, are still to do in #69, now that there are editor windows
  ([plugin-editor-windows.md](plugin-editor-windows.md)).
