// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

// The plugin editors that plugin host processes dock into Kuhbeat's windows on X11, as children of them
// (pluginhost/editorframesx11.cpp, docs/features/plugin-editor-windows.md). For the UI thread; display is SDL's.
namespace gnubase::ui
{
	// Before the window is destroyed: puts the editors in it back on the desktop, hidden, as the server would destroy
	// them with it, under their plugins.
	void releaseX11Editors(void* display, uint64_t window);

	// Takes the keyboard focus back from an editor in the window, as the user clicked elsewhere in it: the window
	// manager still has it as the active window, and gives it no focus anew.
	void takeX11Focus(void* display, uint64_t window);
}
