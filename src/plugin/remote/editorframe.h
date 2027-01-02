// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/extensions.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace gnubase::plugin::remote
{
	// What the user does with an editor's frame window. Called on the host process's main thread.
	class EditorFrameListener
	{
	public:
		EditorFrameListener() = default;
		EditorFrameListener(const EditorFrameListener&) = delete;
		EditorFrameListener& operator=(const EditorFrameListener&) = delete;

		// The size the editor takes that is nearest to this one: the frame offers it while the user drags its border.
		virtual void frameAdjustSize(uint32_t& width, uint32_t& height) = 0;
		// The user resized the frame's content.
		virtual void frameResized(uint32_t width, uint32_t height) = 0;
		// The user closed the frame, which stays until its owner destroys it.
		virtual void frameClosed() = 0;
		// The frame is now on a monitor of this scale. Only of a frame that setScales(true) made.
		virtual void frameScaled(double scale) = 0;
		// A key press or release that the editor doesn't use.
		virtual void frameKey(const KeyEvent& key) = 0;
		// The frame window's outer rectangle on the desktop, in its pixels, changed: it moved, the user or the editor
		// resized it, or its borders or scale changed.
		virtual void frameMoved(int32_t x, int32_t y, uint32_t width, uint32_t height) = 0;
		// A mouse button went down in a window of the frame or of its view, as a click into the editor is: GNUbase
		// closes the menus its editor header has open, which a click outside them closes (#69).
		virtual void framePressed() = 0;

	protected:
		~EditorFrameListener() = default;
	};

	// The top-level window of the plugin host process that holds an embedded editor's view (docs/plugin-api.md,
	// "Editors across processes"). The host process makes them (pluginhost/editorframes.h); a PluginStub owns the one
	// of its plugin's editor. Sizes are the content's, without the title bar and the borders. Main thread only.
	class EditorFrame
	{
	public:
		EditorFrame() = default;
		virtual ~EditorFrame() = default;
		EditorFrame(const EditorFrame&) = delete;
		EditorFrame& operator=(const EditorFrame&) = delete;

		// The parent for the editor's view.
		virtual WindowHandle window() const = 0;
		// The frame window's outer rectangle on the desktop, in its pixels; false where the host has no frames.
		virtual bool bounds(EditorArea& /*bounds*/) const { return false; }
		// Tells the listener nothing: only the user's changes are reported.
		virtual void setSize(uint32_t width, uint32_t height) = 0;
		// Whether the user can drag its border.
		virtual void setResizable(bool resizable) = 0;
		virtual void show() = 0;
		virtual void hide() = 0;
		// The window of GNUbase's that it is to stay in front of, where the host can't find it itself: on Wayland.
		virtual void setOwner(const WindowHandle& /*owner*/) {}
		// What its content shows, also where no monitor shows it: the editor paints it now. False while it is hidden
		// or if the system can't.
		virtual bool capture(EditorImage& image) = 0;
		// Whether it was shown, but the system hasn't put it on the screen yet: capture() may succeed soon.
		virtual bool appears() const { return false; }
		// Puts it over an area of the desktop, without a title bar or borders, or with null makes it a window of its
		// own again; it stays hidden or shown. width and height become the content's size. False if the system can't,
		// as on Wayland, where no window can be placed over another process's.
		virtual bool dock(const EditorArea* /*area*/, uint32_t& /*width*/, uint32_t& /*height*/) { return false; }

		// The scale of the monitor it is on, for an editor that draws at a scale: 1.0 where the OS scales the views.
		virtual double scale() const { return 1.0; }
		// Whether the editor draws at the scale it was given, so that its sizes are the monitor's pixels; otherwise
		// the OS scales the frame as a whole. Before window() becomes the editor's parent, as it changes the window.
		// Returns whether threadContext() is another one now, which an editor made before doesn't fit.
		virtual bool setScales(bool /*scales*/) { return false; }
		// While it lives, this thread sees windows and sizes as the frame does: around calls of the plugin, which
		// makes its windows in them.
		virtual std::shared_ptr<void> threadContext() const { return {}; }
	};

	// The windows a floating editor makes for itself, which have no frame of the host process to forward their keys
	// (docs/features/plugin-editor-keys.md). The host process makes one before the plugin creates a floating editor and
	// finds the windows the plugin makes on its main thread. Main thread only.
	class FloatingEditor
	{
	public:
		FloatingEditor() = default;
		virtual ~FloatingEditor() = default;
		FloatingEditor(const FloatingEditor&) = delete;
		FloatingEditor& operator=(const FloatingEditor&) = delete;
		FloatingEditor(FloatingEditor&&) = delete;
		FloatingEditor& operator=(FloatingEditor&&) = delete;

		// The plugin has created its editor, and right before and after each show, which may make its window
		// then.
		virtual void created() = 0;
		virtual void beforeShow() = 0;
		virtual void shown() = 0;
		// The plugin has hidden its editor.
		virtual void hidden() {}
		// The window of GNUbase's that it is to stay in front of, where the window system takes that from another
		// process; no handle if there is none.
		virtual WindowHandle owner() const { return {}; }
	};

	// Makes a hidden frame with a title for an editor of a window API; null if the host has none for it.
	using EditorFrameFactory = std::function<std::unique_ptr<EditorFrame>(
		WindowApi api, const std::string& title, EditorFrameListener& listener)>;

	// Watches a floating editor's own windows for the keys it doesn't use; empty where the host has none for it.
	using FloatingEditorFactory =
		std::function<std::unique_ptr<FloatingEditor>(WindowApi api, EditorFrameListener& listener)>;
}
