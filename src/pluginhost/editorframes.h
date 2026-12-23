// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/remote/editorframe.h"

#include <cstdint>
#include <functional>

namespace gnubase::pluginhost
{
	// The windows of the plugin host process: it makes the frames for the plugins' editors, runs the window messages of
	// the main thread and keeps the editors in front of GNUbase's windows (docs/features/plugin-editor-windows.md). On
	// Windows so far; elsewhere there are no frames and no messages. One per process, used on its main thread.
	class EditorFrames
	{
	public:
		// visible: false puts the frames where no monitor shows them, for tests and runs without a UI. engine is
		// GNUbase's process. serve answers the engine's requests while the user moves or resizes a frame, when
		// Windows runs a loop of its own; it may destroy frames.
		EditorFrames(bool visible, uint32_t engine, const std::function<void()>& serve);
		~EditorFrames();
		EditorFrames(const EditorFrames&) = delete;
		EditorFrames& operator=(const EditorFrames&) = delete;
		EditorFrames(EditorFrames&&) = delete;
		EditorFrames& operator=(EditorFrames&&) = delete;

		// The frames must go before the EditorFrames.
		const plugin::remote::EditorFrameFactory& factory() const { return m_factory; }

		// Handles the window messages that wait: those of the frames, and of the windows plugins opened themselves.
		static void pump();

	private:
		plugin::remote::EditorFrameFactory m_factory; // empty where the host has no frames
	};
}
