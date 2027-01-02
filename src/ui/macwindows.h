// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/windowsystem.h"

#include <functional>
#include <memory>

namespace gnubase::ui
{
	// Whether an area of the desktop, in SDL's coordinates, can't be seen on a window of this application, an NSWindow:
	// another one of its windows is in front of it there, it is on a space that doesn't show, or the user has hidden
	// the application. Menus and tooltips don't count, nor does anything for a window that isn't open on any space. For
	// WindowSystem::covered on macOS, on the main thread.
	bool macWindowCovered(void* window, const Rect& area);

	// Whether this is the application with the menu bar. A plugin editor can have the keys meanwhile.
	bool macApplicationActive();

	// Whether the plugin editors' frames show, as their host processes decide it (pluginhost/editorframes.mm): GNUbase
	// or one of its plugin hosts is the active application, and a window of GNUbase's is on a space that shows.
	bool macFramesShow();
	// Calls changed on the main thread, from the run loop, when that may have changed, as long as the result lives.
	std::shared_ptr<void> watchMacFramesShow(std::function<void()> changed);
	// Puts a window of this application, an NSWindow, into the layer of those frames, on every space they show on.
	void macJoinFrameLayer(void* window);
}
