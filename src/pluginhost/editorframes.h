// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/remote/editorframe.h"

#include <cstdint>
#include <functional>

namespace gnubase::pluginhost
{
	// The windows of the plugin host process: it makes the frames for the plugins' editors, runs the window messages of
	// the main thread and keeps the editors in front of GNUbase's windows (docs/features/plugin-editor-windows.md).
	// Frames are on Windows, macOS, X11 and Wayland. One per process, made on its main thread before any plugin file is
	// loaded, since it initializes OLE there on Windows, and used on that thread.
	class EditorFrames
	{
	public:
		// visible: false puts the frames where no monitor shows them, for tests and runs without a UI. engine is
		// GNUbase's process. serve answers the engine's requests while the user moves or resizes a frame, or on macOS
		// drags a control, when the OS runs a loop of its own; it may destroy frames.
		EditorFrames(bool visible, uint32_t engine, const std::function<void()>& serve);
		~EditorFrames();
		EditorFrames(const EditorFrames&) = delete;
		EditorFrames& operator=(const EditorFrames&) = delete;
		EditorFrames(EditorFrames&&) = delete;
		EditorFrames& operator=(EditorFrames&&) = delete;

		// The frames and floating editors' windows must go before the EditorFrames.
		const plugin::remote::EditorFrameFactory& factory() const { return m_factory; }
		const plugin::remote::FloatingEditorFactory& floatingFactory() const { return m_floatingFactory; }

		// Handles the window messages that wait: those of the frames, and of the windows plugins opened themselves. On
		// macOS it runs the main run loop, for the blocks, timers and sources of plugins. Never waits. Then calls
		// serve, on macOS with an autorelease pool around both, as every turn of an application's main loop has.
		static void pump(const std::function<void()>& serve);

	private:
		plugin::remote::EditorFrameFactory m_factory;            // empty where the host has no frames
		plugin::remote::FloatingEditorFactory m_floatingFactory; // empty where floating editors' keys aren't found
	};
}
